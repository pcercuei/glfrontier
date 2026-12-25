# Analyse du renderer OpenGL (src/gl.c)

Ce document liste les bugs et les fonctionnalités incomplètes trouvés en
analysant [src/gl.c](src/gl.c) (le renderer `WITH_GL`), en le comparant au
renderer logiciel [src/soft.c](src/soft.c) et à son intégration dans
[src/hostcall.c](src/hostcall.c) / [src/screen.h](src/screen.h).

## Contexte / architecture

- Le jeu 68k émulé appelle des "hostcalls" `Nu_Put*` / `Nu_Complex*` pour
  chaque primitive 3D de la frame courante. En mode GL, ces primitives ne
  sont **pas** dessinées immédiatement : elles sont sérialisées dans un
  buffer (`obj_data_area`) et indexées dans un arbre binaire trié par
  profondeur (`struct ZNode`, `znode_insert`), pour être dessinées plus
  tard dans l'ordre "peintre" (`draw_3dview`), du plus loin au plus proche.
- Une fois la frame 68k terminée, `Nu_DrawScreen()` parcourt l'arbre,
  dessine chaque primitive avec OpenGL fixed-function (`glBegin`/`glEnd`,
  éclairage `GL_LIGHT0`/`GL_LIGHT1`), puis compose par-dessus le bitmap 2D
  du panneau de contrôle (`draw_control_panel`, rendu comme texture).
- Trois modes : `R_OLD` (le renderer logiciel 68k d'origine, aucune des
  primitives `Nu_Put*` GL n'est utilisée), `R_GL` (solide/éclairé),
  `R_GLWIRE` (fil de fer). Basculé avec la touche `E`
  ([src/shortcut.c](src/shortcut.c#L75)).

## Bugs identifiés

### 1. Lecture hors-limites dans `draw_control_panel()` (sévérité : haute)

[src/gl.c](src/gl.c#L456-L471)

```c
unsigned int line[320];
...
for (y=0; y<200; y++) {
    ...
    for (x=0; x<320; x++) { line[x] = ...; }
    glTexSubImage2D (GL_TEXTURE_2D, 0, 0, y, 320, 2, GL_RGBA, GL_UNSIGNED_BYTE, line);
}
```

`line` ne contient que 320 pixels (une seule ligne), mais l'appel demande
une sous-image de hauteur **2** (`320, 2`). OpenGL va donc lire 320 pixels
supplémentaires juste après la fin du tableau `line` sur la pile — un
dépassement de tampon de 1280 octets, exécuté 200 fois par frame. C'est un
comportement indéfini (UB) : selon la plateforme/le compilateur, cela peut
rester "silencieux" (les lignes fantômes sont réécrites par l'itération
suivante), planter, ou faire fuiter des données de la pile (`pal`, `scr`,
`x`, `y`) dans la texture. Sur macOS/arm64 ou avec un binaire durci
(stack-protector, ASan), c'est un candidat direct à des artefacts visuels
aléatoires voire des crashs.

**Correctif** : remplacer `2` par `1`.

### 2. Fuite mémoire dans `combineCallback()` (sévérité : basse, mais fuite continue)

[src/gl.c](src/gl.c#L860)

```c
void CALLBACK combineCallback(...)
{
   GLdouble *vertex = (GLdouble *) malloc(3 * sizeof(GLdouble));
   ...
   *dataOut = vertex;
}
```

GLU appelle ce callback à chaque intersection d'arêtes pendant la
tessellation (`gluTessBeginPolygon`/`gluTessEndPolygon` dans
`Nu_DrawComplexStart`/`Nu_DrawComplexEnd`). Le pointeur alloué n'est
jamais libéré. Comme la tessellation est utilisée pour les formes
complexes (stations spatiales, etc.), sur une session longue cela peut
accumuler des allocations non libérées.

**Correctif** : conserver la liste des pointeurs alloués pendant
`gluTessBeginPolygon`/`EndPolygon` (ex. dans un buffer scratch réinitialisé
à chaque appel) et les `free()` juste après `gluTessEndPolygon` dans
`Nu_DrawComplexEnd`.

### 3. Pas de "billboard" pour les cercles/points scintillants (sévérité : moyenne)

`Nu_DrawTwinklyCircle`, `Nu_DrawCircle`, `Nu_DrawBlob`
([src/gl.c](src/gl.c#L1000), [src/gl.c](src/gl.c#L1514), [src/gl.c](src/gl.c#L1706))
dessinent un disque avec `gluDisk`, placé avec un simple `glTranslatef`
mais **sans annuler la rotation de la caméra** (pas de billboard face à la
caméra). Dans le jeu d'origine ces éléments représentent des points/halos
lumineux (étoiles scintillantes, feux de balise, etc.) censés toujours
faire face au joueur. En 3D réelle, vus presque de profil, ces disques se
réduisent à une ligne quasi invisible — un défaut visuel classique de
"rendu incomplet" (objets qui disparaissent selon l'angle de caméra).

**Correctif** : avant de dessiner le disque, annuler la rotation de la
modelview courante (billboard sphérique classique : extraire uniquement la
translation de la matrice modelview courante, ou dessiner un quad texturé
toujours face-caméra plutôt qu'un `gluDisk`).

### 4. Aspect ratio 3D figé, indépendant de la résolution réelle (sévérité : moyenne)

[src/gl.c](src/gl.c#L121)

```c
gluPerspective (36.5f, 1.9f, 1.0f, 10000000000.0f);
```

L'aspect ratio de la projection est une constante (`1.9`), correspondant à
320×168. Mais `set_main_viewport()` utilise le vrai `screen_w`/`screen_h`
(configurable via `--size`, voir [src/main.c](src/main.c#L204-L210)). Si
la fenêtre n'a pas exactement ce ratio, la scène 3D sera étirée/écrasée
horizontalement ou verticalement par rapport au panneau de contrôle 2D
(qui lui reste toujours en 320×200 logique).

**Correctif** : recalculer l'aspect ratio à partir de
`screen_w`/`(screen_h - ctrl_h)` à chaque appel de `change_vidmode()` (et
idéalement à chaque redimensionnement, si supporté un jour).

### 5. Depth test jamais réactivé (sévérité : basse à moyenne, dépend des scènes)

[src/gl.c](src/gl.c#L133-L138) désactive `GL_DEPTH_TEST` à l'initialisation
et ce n'est réactivé nulle part ailleurs dans le fichier. Le tri de
profondeur repose donc entièrement sur l'arbre binaire `ZNode` construit à
partir de la valeur `D4` fournie par le 68k (ordre peintre). Cela
fonctionne pour des primitives simples bien ordonnées, mais ne gère pas
les cas d'auto-intersection à l'intérieur d'un même noeud (ex. la sphère
de planète en `Nu_DrawPlanet`, qui est un objet plein dessiné en un seul
noeud znode: ses faces arrière/avant ne sont pas z-testées entre elles, on
compte uniquement sur `glCullFace(GL_BACK)`/`GL_CULL_FACE` pour ça).

**Remarque** : ce n'est pas forcément un bug à corriger aveuglément (activer
le depth test partout casserait le compositing 2D/texture actuel), mais
c'est une limite d'architecture à garder en tête si des artefacts de
superposition apparaissent (ex. vaisseaux/anneaux qui se chevauchent mal).

## Fonctionnalités explicitement incomplètes (annotées par l'auteur d'origine)

### 6. `Nu_PutPlanet` / `Nu_DrawPlanet` — rendu des surfaces planétaires (corrigé)

**Comment le jeu dessine une planète** (fe2.s `L3cd9c_ProjectPlanet`) :
aucune texture. Après l'en-tête (flags + couleurs de base, couches
d'atmosphère), le modèle contient une liste d'éléments de surface codée en
octets (continents, mers, calottes...) : des polygones sur la sphère
(sommets `x y z` en octets signés) et des cercles. Chaque élément porte un
code couleur ; le scan-converter 2D (`L35b28_DrawPlanet`) remplit en
pair/impair en faisant un **XOR** des codes, qui indexent une table de 16
couleurs préparée en `0-30(a3)`. Le jour/la nuit sont d'autres « éléments »
XOR : le terminateur (bit 7 des flags) et deux petits cercles de pénombre à
75,5° et 82,8° du point subsolaire (bits 6 et 5). Les côtes sont fractales :
chaque arête est subdivisée (`L3de2e`) avec un déplacement aléatoire du
milieu le long des axes du modèle, tiré d'un générateur seedé par l'objet
(`118(objet)`) dont l'état est sauvé/restauré à chaque subdivision — le
déplacement d'un milieu ne dépend donc que de sa position dans l'arbre de
subdivision, pas de la profondeur atteinte (qui, elle, dépend de la vue).

**Ce que fait le renderer GL maintenant** : la même chose que le ST, en
géométrie, sans aucune texture.

- `fe2.s` passe à `Nu_PutPlanet` l'adresse de la liste d'éléments
  (`planet_features`), celle du modèle (`planet_model`) et les niveaux de
  détail ; `a3` pointe toujours sur la table de couleurs.
- [src/planet.c](src/planet.c) décode la liste une fois par planète puis, à
  chaque image, parcourt les contours en espace caméra : chaque arête est
  subdivisée, avec le générateur aléatoire et les déplacements fractals du
  jeu, jusqu'à ce que ses morceaux fassent environ un pixel. Les contours
  sont coupés à l'horizon, projetés et découpés à l'écran.
- `Nu_DrawPlanet` les combine dans le **stencil buffer** : chaque contour
  inverse les bits de son code (`GL_INVERT`), ce qui est exactement le XOR
  du ST, puis chaque couleur est peinte là où son index apparaît. Le
  terminateur et les bandes de pénombre sont des contours comme les autres.
- Le sol sous un vaisseau posé n'est pas un cas particulier : ce sont les
  mêmes contours, vus de plus près.
- Le rayon est recalculé exactement depuis le modèle (celui du jeu a perdu
  ses bits de poids faible). Les astroports étant posés un peu au-dessus de
  la sphère du modèle, la surface est remontée progressivement vers la
  caméra sous 0,2 % du rayon (`planet_ground_radius`) ; le ST le fait aussi,
  d'un coup (`l3cfca`).
- Les couches d'atmosphère du modèle sont dessinées : liseré autour de la
  planète vue de près, bandes de ciel au-dessus de l'horizon au sol.

En mode fil de fer (Ctrl-E) on voit directement les contours.

### 6b. Marquages au sol des astroports invisibles (corrigé)

Pistes, routes et lacs des astroports n'apparaissaient pas en GL : un grand
polygone de terrain vert, situé *sous* l'astroport, était peint par-dessus.

Cause : le jeu ne trie pas tout dans un seul arbre de profondeur. La
commande objet $15 (`L3a4b4`) insère un nœud et en fait la racine d'un
**sous-arbre** ; tout ce qui suit y est trié jusqu'au dépilement
(`l3a494`, commenté « this is the detail of Z-sorting i have not
implemented... »), et le sous-arbre est peint d'un bloc à la place de ce
nœud. Le renderer GL aplatissait tout dans un arbre global, ce qui
changeait l'ordre entre le terrain de fond et le groupe des décors au sol.

Correctif : hostcalls `Nu_ZTreePush` / `Nu_ZTreePop` (0x7b / 0x7c) et
primitive `NU_SUBTREE` dans gl.c, qui reproduisent les arbres imbriqués.

Au passage : quand un polygone complexe marqué pour cela (bit 7 de
`-186(a6)`) traverse le plan proche, le jeu l'abandonne et efface ce qu'il
avait déjà émis (`L3b7ba`). Le hostcall `Nu_ComplexAbort` (0x7a) fait
oublier ce polygone au renderer GL aussi (cas non rencontré dans l'intro).

### 7. `Nu_PutOval` / `Nu_DrawOval` — "this primitive is WRONG"

[src/gl.c](src/gl.c#L1611-L1642)

Le code lit bien 3 angles (`d`, `e`, `f`) depuis le 68k mais les 3 lignes
`glRotatef` correspondantes sont commentées :

```c
//glRotatef (RAD_2_DEG*M_PI*(d/32768.0f), 0.0f, 1.0f, 0.0f);
//glRotatef (RAD_2_DEG*M_PI*(e/32768.0f), 1.0f, 0.0f, 0.0f);
//glRotatef (-RAD_2_DEG*M_PI*(f/65536.0f), 0.0f, 1.0f, 0.0f);
```

Résultat : l'ovale est toujours dessiné comme un disque plat non orienté
(orientation d'origine ignorée). Utilisé probablement pour les anneaux
planétaires ou des effets similaires — visuellement, ils apparaîtront à
plat quelle que soit l'inclinaison prévue par le jeu.

**Piste de correctif** : réactiver les `glRotatef`, mais il faudra vérifier
le bon ordre des rotations et le facteur d'échelle des angles (le
commentaire "WRONG" suggère que la tentative précédente donnait un
résultat visuellement incorrect, pas juste "non implémenté").

### 8. `Nu_PutTeardrop` — "a bit crap ... as you will see by panning around"

[src/gl.c](src/gl.c#L1095)

Utilisé pour les flammes/réacteurs (moteurs, cheminées d'industrie). La
forme est un ruban de Bézier construit dans le plan perpendiculaire à la
direction du jet (`ppd`), mais sans billboard face-caméra : en tournant
autour de l'objet, l'épaisseur du "ruban" varie de façon irréaliste
(visible de plein fouet sous un angle, quasi invisible sous un autre) — le
même problème de fond que le point 3 (pas de billboard), mais assumé
explicitement comme non résolu par l'auteur d'origine.

## Petits points de nettoyage (sans impact visuel confirmé)

- `Nu_DrawCircle` et `Nu_DrawTwinklyCircle` calculent `isize` (un
  swap 16 bits de `dreg2`) mais ne l'utilisent jamais — code mort qui
  laisse penser qu'un calcul de taille/échelle est resté inachevé.
- L'allocation initiale de `screen_tex` utilise `GL_INT` comme type de
  pixel ([src/gl.c](src/gl.c#L127)) alors que toutes les mises à jour
  suivantes (`glTexSubImage2D`) utilisent `GL_UNSIGNED_BYTE`. Sans
  conséquence pratique ici (les données initiales sont `NULL`), mais
  incohérent et à corriger par souci de clarté.

## Recommandations, par priorité

1. **Corriger le dépassement de tampon dans `draw_control_panel()`**
   (hauteur `2` → `1`) — c'est un bug mémoire réel, pas juste cosmétique.
2. **Ajouter le billboard face-caméra** pour les disques/points scintillants
   et le teardrop — impact visuel direct et régulier en jeu (le plus
   probable candidat pour "le rendu est incomplet").
3. **Corriger l'aspect ratio 3D** pour qu'il suive la résolution réelle de
   la fenêtre.
4. **Réactiver/corriger la rotation de `Nu_DrawOval`**.
5. Fuite mémoire de `combineCallback` — à corriger si des sessions de jeu
   longues sont un cas d'usage visé.
6. ~~Surface des planètes dans `Nu_DrawPlanet`~~ — fait, voir le
   point 6.

Dis-moi lesquels tu veux que je corrige en premier (je recommande de
commencer par le point 1, qui est un vrai bug mémoire, puis le point 2 qui
devrait avoir l'impact visuel le plus visible).
