/*
 * Planet surface geometry for the GL renderer.
 *
 * How the ST renderer draws a planet surface
 * ------------------------------------------
 *
 * fe2.s L3cd9c_ProjectPlanet does not texture anything: after the planet
 * header (flags + base colours, atmosphere layers) the model carries a
 * byte coded list of surface features (read from L3d3f0 on):
 *
 *	feature := code frac vertex+ 0		polygon (continent, sea...)
 *		 | code|$80 x y z angle		circle (ice cap, crater...)
 *	list	:= feature* 0
 *	vertex	:= x y z			signed bytes, model space
 *		 | x y z 0 r			bounding circle, not drawn
 *
 * Every feature is projected onto the planet (L3da98_ProjectPlanetCoord),
 * turned into a 2D outline and scan converted with an even-odd rule where
 * each edge XORs its feature 'code' into the current colour index
 * (L35b28_DrawPlanet): the colour of a point is the XOR of the codes of
 * all the features containing it, so a lake inside a continent can give
 * the sea colour back. The index selects one of 16 colours prepared in
 * 0-30(a3), the base colours in the model plus the light's tints.
 *
 * Day and night work the same way (end of L3d3f0): when bit 7 of the
 * model flags is set the terminator is drawn as one more 'feature', a
 * great circle perpendicular to the light, XORing $20 over the sunward
 * hemisphere. Bit 6 adds a small circle 75.5 degrees from the sub-solar
 * point, and bit 5 another one at 82.8 degrees, giving the characteristic
 * bands of decreasing brightness towards the terminator (light_circles).
 *
 * Polygon edges are not straight: when it is on screen, an edge is split
 * recursively (L3de2e) and each midpoint is pushed around by a random
 * fraction of the planet's model axes, which is what makes the coast
 * lines fractal. The random numbers come from a simple generator seeded
 * by the planet object (118(object)): each edge takes the next value, and
 * each subdivision pushes and restores the generator state, so the
 * displacement of a given midpoint only depends on its position in the
 * subdivision tree and not on how far the tree was expanded. The ST only
 * expands it as far as the screen resolution needs, we expand it as far
 * as our own resolution needs, and get the very same coast lines.
 *
 * The magnitude of the displacements works out independent of the view:
 * the level L midpoint of an edge is displaced by 32767 >> d6 along each
 * chosen axis, relative to endpoints of length R_units, with
 *	d6 = frac + s + L - 6 - detail/2	(+1 at random)
 *	R_units = m << 16 >> s
 * where m is the normalized radius word of the model and s the display
 * scale shift (192(a3)), which cancels out. We simply use s = 16.
 *
 * What this file does
 * -------------------
 *
 * The same thing, for GL and at any resolution. psurf_get parses the
 * feature list once per planet. Every frame psurf_outlines walks the
 * outlines, in viewing space like the ST, splitting each edge until its
 * pieces are about a pixel long on screen, and hands out closed 2D polygons
 * for gl.c to XOR together in the stencil buffer. There is no texture and
 * no stored mesh: coast lines are as sharp as the screen from orbit down to
 * the ground, and the same everywhere since the subdivision tree is.
 *
 * Only the part of the surface facing the camera, the cap inside the
 * horizon circle, can be drawn, so outlines have to be cut there. Pushing
 * every point beyond the horizon back onto the horizon circle, along the
 * great circle through the point under the camera, does it: the outline
 * stays closed, and nothing changes on the visible side. The one thing
 * that can go wrong is an outline enclosing A, the point opposite the
 * camera, which has no direction to be pushed along: such an outline comes
 * out inside out. That is why psurf_outlines returns a code: the features
 * containing A, to be XORed over the whole disc.
 *
 * Which side of a spherical polygon is 'inside' is not defined by the
 * outline alone. The ST takes whatever encloses the screen projection;
 * we take the side that does not contain the point opposite the feature's
 * centre, which is the same thing for any feature smaller than a
 * hemisphere.
 */

#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "../m68000.h"
#include "planet.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* safety net only: the pixel size stops the recursion long before */
#define MAX_LEVEL	28
#define MAX_POLYS	256
#define MAX_POLY_VERTS	256

struct PSPoly {
	int code;
	int frac;		/* 0: no fractal displacement */
	int circle;
	/* circle: centre direction, cosine and sine of its angular radius */
	double cdir[3], ccos, crad;
	/* polygon: unit vertices and the generator state of each edge */
	int n;
	double (*v)[3];
	unsigned int *state;
	/* a point outside the feature, see the header comment */
	double ref[3];
};

struct PSurf {
	unsigned int feat_addr, seed;
	int radius_word, detail;
	/* normalized radius mantissa, 0x4000..0x7fff */
	int m;
	int npolys;
	struct PSPoly polys[MAX_POLYS];
};

/* ---- small vector helpers ------------------------------------------- */

static inline double dot3 (const double a[3], const double b[3])
{
	return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}

static inline void cross3d (const double a[3], const double b[3], double o[3])
{
	o[0] = a[1]*b[2] - a[2]*b[1];
	o[1] = a[2]*b[0] - a[0]*b[2];
	o[2] = a[0]*b[1] - a[1]*b[0];
}

static inline double norm3 (double a[3])
{
	double l = sqrt (dot3 (a, a));
	if (l > 0.0) { a[0] /= l; a[1] /= l; a[2] /= l; }
	return l;
}

static inline double angle3 (const double a[3], const double b[3])
{
	/* atan2 form: accurate for tiny angles, unlike acos */
	double c[3];
	cross3d (a, b, c);
	return atan2 (sqrt (dot3 (c, c)), dot3 (a, b));
}

/* any unit vector perpendicular to unit vector n */
static void perp3 (const double n[3], double o[3])
{
	double t[3] = { 1.0, 0.0, 0.0 };
	if (fabs (n[0]) > 0.6) { t[0] = 0.0; t[1] = 1.0; }
	cross3d (n, t, o);
	norm3 (o);
}

/* ---- the ST's random number generator (L3ddc4, L3de2e) --------------- */

static inline unsigned int rng_step (unsigned int s)
{
	return s + ((s << 16) | (s >> 16));
}

/* ---- parsing --------------------------------------------------------- */

static inline int rdbyte (unsigned int *p)
{
	return (signed char) STMemory_ReadByte ((*p)++);
}

static void poly_finish (struct PSPoly *p)
{
	double c[3] = { 0.0, 0.0, 0.0 };
	int i;

	for (i = 0; i < p->n; i++) {
		c[0] += p->v[i][0]; c[1] += p->v[i][1]; c[2] += p->v[i][2];
	}
	if (norm3 (c) == 0.0) c[2] = 1.0;
	p->ref[0] = -c[0]; p->ref[1] = -c[1]; p->ref[2] = -c[2];
}

static void add_circle (struct PSurf *s, int code, const double dir[3], int angle_byte,
			unsigned int *state)
{
	struct PSPoly *p;
	/* BAM, 65536 = full turn */
	double a = (double) (angle_byte << 6) * 2.0 * M_PI / 65536.0;
	double sn = sin (a), cs = cos (a);
	int i;

	/* L3dc2c: circles smaller than 100 units (planet radius <= 0x4000)
	 * are not drawn, and then do not use random numbers either. The
	 * display radius varies a little with distance; use a typical one. */
	if (sn * s->m * 0.5 * 1.0215 < 100.0) return;
	/* four edges, never displaced (174(a3) is cleared for circles) */
	for (i = 0; i < 4; i++) *state = rng_step (*state);

	if (s->npolys >= MAX_POLYS) return;
	p = &s->polys[s->npolys++];
	memset (p, 0, sizeof (*p));
	p->code = code;
	p->circle = 1;
	memcpy (p->cdir, dir, sizeof (p->cdir));
	p->ccos = cs;
	p->crad = sn;
}

static void parse (struct PSurf *s)
{
	unsigned int p = s->feat_addr;
	unsigned int state = s->seed;
	double verts[MAX_POLY_VERTS][3];
	int d7;

	for (;;) {
		d7 = rdbyte (&p);
		if (d7 == 0) break;

		if (d7 & 0x80) {
			/* l3db7c: circle(s) on the planet surface */
			double dir[3];
			int ang;
			dir[0] = rdbyte (&p);
			dir[1] = rdbyte (&p);
			dir[2] = rdbyte (&p);
			ang = rdbyte (&p) & 0xff;
			if (norm3 (dir) == 0.0) continue;
			if (d7 & 0x40) {
				/* the opposite circle too (both polar caps), first */
				double o[3] = { -dir[0], -dir[1], -dir[2] };
				add_circle (s, d7 & 0x1c, o, ang, &state);
			}
			add_circle (s, d7 & 0x1c, dir, ang, &state);
		} else {
			/* L3d41e: polygon */
			struct PSPoly *poly;
			int frac, n = 0, x, y, z, i;

			frac = rdbyte (&p);
			x = rdbyte (&p);
			for (;;) {
				y = rdbyte (&p);
				z = rdbyte (&p);
				if (n == 0 && STMemory_ReadByte (p) == 0) {
					/* bounding circle of the feature, used by the ST to
					 * tell whether the camera is inside it */
					p += 2;
					x = rdbyte (&p);
					continue;
				}
				if (n < MAX_POLY_VERTS) {
					verts[n][0] = x; verts[n][1] = y; verts[n][2] = z;
					if (norm3 (verts[n]) > 0.0) n++;
				}
				x = rdbyte (&p);
				if (x == 0) break;
			}
			if (n < 2) {
				state = rng_step (state);
				continue;
			}
			if (s->npolys >= MAX_POLYS) break;
			poly = &s->polys[s->npolys++];
			memset (poly, 0, sizeof (*poly));
			poly->code = d7 & 0x3c;
			poly->frac = frac;
			poly->n = n;
			poly->v = malloc (n * sizeof (*poly->v));
			poly->state = malloc (n * sizeof (*poly->state));
			memcpy (poly->v, verts, n * sizeof (*poly->v));
			/* one generator step per edge, closing edge included */
			for (i = 0; i < n; i++) {
				poly->state[i] = state;
				state = rng_step (state);
			}
			poly_finish (poly);
		}
	}
}

#define PSURF_CACHE	8
static struct PSurf *cache[PSURF_CACHE];
static int cache_next;

static void psurf_free (struct PSurf *s)
{
	int i;
	for (i = 0; i < s->npolys; i++) {
		free (s->polys[i].v);
		free (s->polys[i].state);
	}
	free (s);
}

struct PSurf *psurf_get (unsigned int feat_addr, unsigned int seed, int radius_word, int detail)
{
	struct PSurf *s;
	int i, m;

	for (i = 0; i < PSURF_CACHE; i++) {
		s = cache[i];
		if (s && s->feat_addr == feat_addr && s->seed == seed &&
		    s->radius_word == radius_word && s->detail == detail)
			return s;
	}

	s = calloc (1, sizeof (*s));
	s->feat_addr = feat_addr;
	s->seed = seed;
	s->radius_word = radius_word;
	s->detail = detail;
	/* l3cdd8: normalize the radius word to 0x4000..0x7fff */
	m = radius_word & 0xffff;
	if (m == 0) m = 0x4000;
	while (!(m & 0x4000)) m <<= 1;
	s->m = m;
	parse (s);

	if (cache[cache_next]) psurf_free (cache[cache_next]);
	cache[cache_next] = s;
	cache_next = (cache_next + 1) % PSURF_CACHE;
	return s;
}

/* ---- the view ---------------------------------------------------------- */

/* the horizon circle is drawn as this many segments */
#define HORIZON_POINTS	720

/* how far outside the screen polygons extend */
#define SCREEN_MARGIN	1.02

struct Ctx {
	const struct PSurf *s;
	const struct PView *v;

	double d;		/* distance to the centre */
	double up[3];		/* from the centre to the camera */
	double e1[3], e2[3];	/* and the plane across */
	double ch, sh, hor;	/* cos, sin of the horizon angle, the angle */

	/* the outline being generated, as arcs between unit vectors from the
	 * centre of the planet, in viewing space */
	double (*pt)[3];
	int npt, maxpt;

	/* the same cut at the horizon, positions in viewing space */
	double (*pos)[3];
	int npos, maxpos;
};

/* kept from frame to frame, only ever grown */
static struct Ctx ctx;

static void view_setup (struct Ctx *x, const struct PView *v)
{
	int i;

	x->v = v;
	x->d = sqrt (dot3 (v->centre, v->centre));
	for (i = 0; i < 3; i++) x->up[i] = -v->centre[i] / x->d;
	perp3 (x->up, x->e1);
	cross3d (x->up, x->e1, x->e2);
	x->ch = v->R / x->d;
	x->sh = sqrt ((1.0 - x->ch) * (1.0 + x->ch));
	x->hor = atan2 (x->sh, x->ch);
}

static void add_point (struct Ctx *x, const double n[3])
{
	if (x->npt == x->maxpt) {
		x->maxpt = x->maxpt ? 2*x->maxpt : 4096;
		x->pt = realloc (x->pt, x->maxpt * sizeof (*x->pt));
	}
	memcpy (x->pt[x->npt++], n, sizeof (*x->pt));
}

/* ---- splitting edges --------------------------------------------------- */

/*
 * Is an arc of length len between a and b, which its displacement can move
 * by up to 'slack', good enough as it is? It is when it cannot be seen, or
 * when splitting it would not show.
 */
static int arc_done (const struct Ctx *x, const double a[3], const double b[3],
		     double len, double slack)
{
	const struct PView *v = x->v;
	double mid[3] = { a[0]+b[0], a[1]+b[1], a[2]+b[2] };
	double p[3], r, dist, px;
	int i;

	if (norm3 (mid) == 0.0) return 0;
	/* everything the arc can become fits in this radius around mid */
	r = 0.5*len + slack;
	if (angle3 (mid, x->up) - r > x->hor) return 1;

	for (i = 0; i < 3; i++) p[i] = v->centre[i] + v->R * mid[i];
	r *= v->R;
	/* behind us, or beside the screen? */
	if (p[2] + r < 0.0) return 1;
	if (fabs (p[0]) - v->tx*SCREEN_MARGIN * p[2] > r * sqrt (1.0 + v->tx*v->tx*SCREEN_MARGIN*SCREEN_MARGIN)) return 1;
	if (fabs (p[1]) - v->ty*SCREEN_MARGIN * p[2] > r * sqrt (1.0 + v->ty*v->ty*SCREEN_MARGIN*SCREEN_MARGIN)) return 1;

	dist = sqrt (dot3 (p, p)) - r;
	if (dist <= 0.0) return 0;
	px = v->focal * v->R / dist;
	/* small, or straight enough: the bulge of an arc is len^2/8 */
	return len * px < 1.5 || (0.125*len*len + slack) * px < 0.25;
}

/* L3de2e: split a polygon edge, with the ST's fractal displacement. Adds
 * the points after a, up to and including b. */
static void split_edge (struct Ctx *x, const struct PSPoly *p,
			const double a[3], const double b[3], unsigned int state, int level)
{
	const struct PSurf *s = x->s;
	double len = angle3 (a, b);
	double slack = 0.0, mid[3];
	unsigned int s1, s2;
	int d6pre = -1, i;

	if (p->frac) {
		d6pre = 2*(p->frac + 16 + level) - 12 - s->detail;
		/* largest possible displacement here and below: sqrt(3) axes,
		 * halving at each level */
		slack = 1.7320508 * 32767.0 / ldexp (1.0, d6pre > 0 ? d6pre >> 1 : 0) / s->m;
	}

	if (level >= MAX_LEVEL || arc_done (x, a, b, len, slack)) {
		add_point (x, b);
		return;
	}

	/* L3ddc4 steps the generator on every edge */
	s1 = rng_step (state);
	s2 = s1;
	for (i = 0; i < 3; i++) mid[i] = s->m * (a[i] + b[i]);

	if (d6pre >= 0) {
		unsigned int d7 = (s1 << 16) | (s1 >> 16);
		unsigned int w = d7 & 0xffff;
		int d6 = d6pre >> 1, axis;
		double step;

		s2 = s1 + d7;
		/* N flag of the swap */
		if (d7 & 0x80000000) d6++;
		step = 32767.0 / ldexp (1.0, d6);
		for (axis = 0; axis < 3; axis++) {
			int bit = (w >> 14) & 1;
			w = (w << 1) & 0xffff;
			if (bit) {
				double st = (w >> 14) & 1 ? -step : step;
				w = (w << 1) & 0xffff;
				/* along the model's axes, seen in viewing space */
				for (i = 0; i < 3; i++) mid[i] += st * x->v->A[i][axis];
			}
		}
	}
	if (norm3 (mid) == 0.0) {
		add_point (x, b);
		return;
	}

	split_edge (x, p, a, mid, s2, level + 1);
	split_edge (x, p, mid, b, rng_step (s2), level + 1);
}

/* circles are split along the small circle, without displacement: coff is
 * its centre, crad its radius */
static void split_circle (struct Ctx *x, const double coff[3], double crad,
			  const double a[3], const double b[3], int level)
{
	double len = angle3 (a, b);
	double mid[3], d[3];
	int i;

	for (i = 0; i < 3; i++) d[i] = (a[i] - coff[i]) + (b[i] - coff[i]);
	/* the smaller the circle, the more it bulges out of the great circle */
	if (level >= MAX_LEVEL || norm3 (d) == 0.0 ||
	    arc_done (x, a, b, len, 0.125 * len*len / crad)) {
		add_point (x, b);
		return;
	}
	for (i = 0; i < 3; i++) mid[i] = coff[i] + crad * d[i];
	norm3 (mid);
	split_circle (x, coff, crad, a, mid, level + 1);
	split_circle (x, coff, crad, mid, b, level + 1);
}

/* the circle of cosine cs and sine sn around dir */
static void circle_points (struct Ctx *x, const double dir[3], double cs, double sn)
{
	double u[3], w[3], coff[3], v[4][3];
	int i;

	perp3 (dir, u);
	cross3d (dir, u, w);
	for (i = 0; i < 3; i++) {
		coff[i] = dir[i] * cs;
		v[0][i] = coff[i] + sn*u[i];
		v[1][i] = coff[i] + sn*w[i];
		v[2][i] = coff[i] - sn*u[i];
		v[3][i] = coff[i] - sn*w[i];
	}
	for (i = 0; i < 4; i++) split_circle (x, coff, sn, v[i], v[(i+1) & 3], 0);
}

/* ---- inside or outside? ------------------------------------------------ */

/* Do the great circle arcs p1-p2 and q1-q2 (each shorter than half a
 * circle) cross? */
static int arcs_cross (const double p1[3], const double p2[3],
		       const double q1[3], const double q2[3])
{
	double n1[3], n2[3], X[3], sp[3], sq[3];

	cross3d (p1, p2, n1);
	if ((dot3 (n1, q1) > 0.0) == (dot3 (n1, q2) > 0.0)) return 0;
	cross3d (q1, q2, n2);
	if ((dot3 (n2, p1) > 0.0) == (dot3 (n2, p2) > 0.0)) return 0;
	/* each arc crosses the other's great circle once, at +X or -X */
	cross3d (n1, n2, X);
	sp[0] = p1[0]+p2[0]; sp[1] = p1[1]+p2[1]; sp[2] = p1[2]+p2[2];
	sq[0] = q1[0]+q2[0]; sq[1] = q1[1]+q2[1]; sq[2] = q1[2]+q2[2];
	return (dot3 (X, sp) > 0.0) == (dot3 (X, sq) > 0.0);
}

/* Is direction q inside the current outline, ref being outside? */
static int inside (const struct Ctx *x, const double q[3], const double ref[3])
{
	double mid[3];
	int i, n = 0;

	/* walk from q to ref, via a point halfway so both arcs stay short */
	for (i = 0; i < 3; i++) mid[i] = q[i] + ref[i];
	if (norm3 (mid) < 1e-6) perp3 (q, mid);

	for (i = 0; i < x->npt; i++) {
		const double *a = x->pt[i], *b = x->pt[(i+1) % x->npt];
		n += arcs_cross (a, b, q, mid) + arcs_cross (a, b, mid, ref);
	}
	return n & 1;
}

/* ---- cutting at the horizon -------------------------------------------- */

static void add_pos (struct Ctx *x, const double n[3])
{
	int i;

	if (x->npos == x->maxpos) {
		x->maxpos = x->maxpos ? 2*x->maxpos : 4096;
		x->pos = realloc (x->pos, x->maxpos * sizeof (*x->pos));
	}
	for (i = 0; i < 3; i++)
		x->pos[x->npos][i] = x->v->centre[i] + x->v->R * n[i];
	x->npos++;
}

static double azimuth (const struct Ctx *x, const double n[3])
{
	return atan2 (dot3 (n, x->e2), dot3 (n, x->e1));
}

static void add_horizon (struct Ctx *x, double az)
{
	double ca = x->sh * cos (az), sa = x->sh * sin (az), n[3];
	int i;

	for (i = 0; i < 3; i++)
		n[i] = x->ch * x->up[i] + ca * x->e1[i] + sa * x->e2[i];
	add_pos (x, n);
}

/* From one point of the horizon to another the short way, through the
 * points psurf_disc uses. Adds the points after az0. */
static void follow_horizon (struct Ctx *x, double az0, double az1)
{
	const double step = 2.0 * M_PI / HORIZON_POINTS;
	double da = az1 - az0;
	int i, i1;

	if (da > M_PI) da -= 2.0 * M_PI;
	if (da < -M_PI) da += 2.0 * M_PI;
	if (da > 0.0) {
		i1 = (int) ceil ((az0 + da) / step);
		for (i = (int) floor (az0 / step) + 1; i < i1; i++) add_horizon (x, i * step);
	} else {
		i1 = (int) floor ((az0 + da) / step);
		for (i = (int) ceil (az0 / step) - 1; i > i1; i--) add_horizon (x, i * step);
	}
	add_horizon (x, az1);
}

/* where the arc a-b, one end on each side, crosses the horizon */
static double crossing (const struct Ctx *x, const double a[3], const double b[3])
{
	double lo[3], hi[3], mid[3];
	int a_in = dot3 (a, x->up) >= x->ch, i;

	memcpy (lo, a, sizeof (lo));
	memcpy (hi, b, sizeof (hi));
	for (i = 0; i < 40; i++) {
		mid[0] = lo[0]+hi[0]; mid[1] = lo[1]+hi[1]; mid[2] = lo[2]+hi[2];
		norm3 (mid);
		if ((dot3 (mid, x->up) >= x->ch) == a_in) memcpy (lo, mid, sizeof (lo));
		else memcpy (hi, mid, sizeof (hi));
	}
	return azimuth (x, lo);
}

static void cut_at_horizon (struct Ctx *x)
{
	int i;

	/* An outline entirely beyond the horizon ends up as nothing, or as the
	 * whole horizon circle if it goes round A. */
	x->npos = 0;
	for (i = 0; i < x->npt; i++) {
		const double *a = x->pt[i], *b = x->pt[(i+1) % x->npt];
		int a_in = dot3 (a, x->up) >= x->ch;
		int b_in = dot3 (b, x->up) >= x->ch;
		double az;

		/* a, or the point of the horizon it was pushed to, is there */
		if (a_in && b_in) {
			add_pos (x, b);
		} else if (a_in) {
			az = crossing (x, a, b);
			add_horizon (x, az);
			follow_horizon (x, az, azimuth (x, b));
		} else if (b_in) {
			follow_horizon (x, azimuth (x, a), crossing (x, a, b));
			add_pos (x, b);
		} else {
			follow_horizon (x, azimuth (x, a), azimuth (x, b));
		}
	}
}

/* ---- projection and clipping ------------------------------------------- */

/* nothing is drawn closer than this */
#define PLANET_NEAR	1.0

/*
 * Project the outline in x->pos and hand it out. Clipping here rather than
 * leaving it to GL keeps the coordinates small, and every polygon made of
 * the exact same edges, so that no pixel is missed or counted twice.
 */
static void project_loop (struct Ctx *x, int code, psurf_loop_fn loop)
{
	/* near plane, then the 4 sides of the screen */
	static double (*buf[2])[2];
	static float (*out)[2];
	static int size;
	double lim[4];
	int n = 0, i, side, cur = 0;

	/* each clip adds at most one point per two edges */
	if (size < 8 * (x->npos + 8)) {
		size = 8 * (x->npos + 8);
		buf[0] = realloc (buf[0], size * sizeof (*buf[0]));
		buf[1] = realloc (buf[1], size * sizeof (*buf[1]));
		out = realloc (out, size * sizeof (*out));
	}

	for (i = 0; i < x->npos; i++) {
		const double *a = x->pos[i], *b = x->pos[(i+1) % x->npos];
		int a_in = a[2] >= PLANET_NEAR, b_in = b[2] >= PLANET_NEAR;

		if (a_in) {
			buf[0][n][0] = a[0] / a[2];
			buf[0][n++][1] = a[1] / a[2];
		}
		if (a_in != b_in) {
			double t = (PLANET_NEAR - a[2]) / (b[2] - a[2]);
			buf[0][n][0] = (a[0] + t*(b[0]-a[0])) / PLANET_NEAR;
			buf[0][n++][1] = (a[1] + t*(b[1]-a[1])) / PLANET_NEAR;
		}
	}

	lim[0] = lim[1] = x->v->tx * SCREEN_MARGIN;
	lim[2] = lim[3] = x->v->ty * SCREEN_MARGIN;
	for (side = 0; side < 4 && n >= 3; side++) {
		double (*in)[2] = buf[cur], (*o)[2] = buf[!cur];
		double sg = side & 1 ? -1.0 : 1.0, l = lim[side];
		int c = side >> 1, m = 0;

		for (i = 0; i < n; i++) {
			const double *a = in[i], *b = in[i+1 < n ? i+1 : 0];
			double da = l - sg*a[c], db = l - sg*b[c];

			if (da >= 0.0) {
				o[m][0] = a[0];
				o[m++][1] = a[1];
			}
			if ((da >= 0.0) != (db >= 0.0)) {
				double t = da / (da - db);
				o[m][c] = sg * l;
				o[m][!c] = a[!c] + t*(b[!c]-a[!c]);
				m++;
			}
		}
		n = m;
		cur = !cur;
	}
	if (n < 3) return;

	for (i = 0; i < n; i++) {
		out[i][0] = (float) buf[cur][i][0];
		out[i][1] = (float) buf[cur][i][1];
	}
	loop (code, (const float (*)[2]) out, n);
}

/* ---- putting it together ----------------------------------------------- */

void psurf_disc (const struct PView *v, psurf_loop_fn loop)
{
	struct Ctx *x = &ctx;
	int i;

	view_setup (x, v);
	x->npos = 0;
	for (i = 0; i < HORIZON_POINTS; i++) add_horizon (x, i * 2.0 * M_PI / HORIZON_POINTS);
	project_loop (x, 0, loop);
}

/* The circles around the sun drawn by the end of L3d3f0: cosine of their
 * angle to the sun, and code. */
static int light_circles (int flags, double cs[3], int code[3])
{
	if (!(flags & 0x80)) return 0;
	cs[0] = 0.0;
	code[0] = 0x20;
	if (!(flags & 0x40)) return 1;
	cs[1] = 0.25;
	if (!(flags & 0x20)) {
		code[1] = 0x30;
		return 2;
	}
	code[1] = 0x20;
	cs[2] = 0.125;
	code[2] = 0x30;
	return 3;
}

static void rotate (const struct PView *v, const double m[3], double o[3])
{
	int i;
	for (i = 0; i < 3; i++)
		o[i] = v->A[i][0]*m[0] + v->A[i][1]*m[1] + v->A[i][2]*m[2];
	/* the engine's matrices are not quite rotations; like it, put the
	 * point back on the sphere (L3da98_ProjectPlanetCoord) */
	norm3 (o);
}

int psurf_outlines (struct PSurf *s, const struct PView *v, psurf_loop_fn loop)
{
	struct Ctx *x = &ctx;
	double A[3], cs[3], dark[3];
	int i, k, n, lcode[3], base = 0;

	x->s = s;
	view_setup (x, v);
	for (i = 0; i < 3; i++) A[i] = -x->up[i];

	for (k = 0; k < s->npolys; k++) {
		const struct PSPoly *p = &s->polys[k];
		double ref[3];

		x->npt = 0;
		if (p->circle) {
			double dir[3];
			rotate (v, p->cdir, dir);
			circle_points (x, dir, p->ccos, p->crad);
			for (i = 0; i < 3; i++) ref[i] = p->ccos < 0.0 ? dir[i] : -dir[i];
		} else {
			double a[3], b[3], first[3];
			rotate (v, p->v[0], first);
			memcpy (a, first, sizeof (a));
			for (i = 0; i < p->n; i++) {
				if (i+1 < p->n) rotate (v, p->v[i+1], b);
				else memcpy (b, first, sizeof (b));
				split_edge (x, p, a, b, p->state[i], 0);
				memcpy (a, b, sizeof (a));
			}
			rotate (v, p->ref, ref);
		}
		/* asked of the outline as it was split, which is what gets drawn,
		 * even for circles */
		if (inside (x, A, ref)) base ^= p->code;
		cut_at_horizon (x);
		project_loop (x, p->code, loop);
	}

	n = light_circles (v->flags, cs, lcode);
	for (i = 0; i < 3; i++) dark[i] = -v->sun[i];
	for (k = 0; k < n; k++) {
		x->npt = 0;
		circle_points (x, v->sun, cs[k], sqrt (1.0 - cs[k]*cs[k]));
		if (inside (x, A, dark)) base ^= lcode[k];
		cut_at_horizon (x);
		project_loop (x, lcode[k], loop);
	}
	return base;
}
