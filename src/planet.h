/*
 * Planet surface geometry for the GL renderer.
 *
 * See planet.c for how the ST renderer draws planet surfaces (fe2.s
 * L3cd9c_ProjectPlanet and friends) and how this reproduces it.
 */
#ifndef _PLANET_H
#define _PLANET_H

/* An opaque, parsed planet surface description (continents, seas, ice
 * caps...). Owned by the cache in planet.c. */
struct PSurf;

/* What is being looked at, and from where. Viewing coordinates are those
 * of the 68k engine: x right, y up, z forward, camera at the origin. */
struct PView {
	double centre[3];	/* planet centre */
	double R;		/* radius, less than the distance to the centre */
	double A[3][3];		/* model -> viewing rotation, A[row][model axis] */
	double sun[3];		/* unit vector towards the sun */
	int flags;		/* high byte of the first word of the model */
	double tx, ty;		/* tangents of the half fields of view */
	double focal;		/* pixels per unit of tangent */
};

/* Receives one closed outline: n points, already projected (x/z, y/z) and
 * clipped to a little more than the screen. Everything it encloses, by the
 * even-odd rule, has 'code' XORed into its colour index. */
typedef void (*psurf_loop_fn) (int code, const float (*xy)[2], int n);

/* Look up (or parse and cache) the surface features of a planet.
 * feat_addr:	68k address of the feature list (fe2.s planet_features)
 * seed:	the planet object's random seed (long at 118(object))
 * radius_word:	high word of the planet model's radius long
 * detail:	L60d4_optdetail2 */
struct PSurf *psurf_get (unsigned int feat_addr, unsigned int seed,
			 int radius_word, int detail);

/* Generate the visible outlines of the surface, those of the light bands
 * included. Returns the code of the points no outline encloses. */
int psurf_outlines (struct PSurf *s, const struct PView *v, psurf_loop_fn loop);

/* Generate the outline of the planet's visible disc, as code 0. */
void psurf_disc (const struct PView *v, psurf_loop_fn loop);

#endif /* _PLANET_H */
