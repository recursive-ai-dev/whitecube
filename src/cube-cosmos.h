// Cosmic zoom for cube-ca, included by cube-ca.c after the cube renderer.
// Phases zoom out from the live cells: cells > geometry > land > planet > stars forming > galaxy > expanding universe.
// The automaton stays the engine: its time-averaged density shapes terrain and gas, and live cells become
// lights on the land, the planet's night side and the lattice. Each phase draws into a scratch layer that is
// added onto the frame with a weight, so neighbouring phases crossfade while their scales slide past each other.

#define COS_NAMES_INIT { "cells", "geometry", "land", "planet", "stars", "galaxy", "universe" }
static const char *const COS_NAMES[COS_PHASES] = COS_NAMES_INIT;
#define COS_SEA 0.52f
#define COS_MAP_W 256
#define COS_MAP_H 128
#define COS_WEB_NODES 36
#define COS_WEB_GALAXIES 4200

static inline float cos_clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float cos_lerp(float a, float b, float t) { return a + (b - a) * t; }
static inline uint32_t cos_rgb(float r, float g, float b) {
	return 0xFF000000u | ((unsigned)cos_clamp(r, 0, 255) << 16) | ((unsigned)cos_clamp(g, 0, 255) << 8) | (unsigned)cos_clamp(b, 0, 255);
}
static inline uint32_t cos_mix_i(uint32_t a, uint32_t b, int t256) {
	if (t256 <= 0) return a;
	if (t256 >= 256) return b;
	int inv = 256 - t256;
	uint32_t rb = (((a & 0x00FF00FFu) * (uint32_t)inv + (b & 0x00FF00FFu) * (uint32_t)t256) >> 8) & 0x00FF00FFu;
	uint32_t g  = (((a & 0x0000FF00u) * (uint32_t)inv + (b & 0x0000FF00u) * (uint32_t)t256) >> 8) & 0x0000FF00u;
	return 0xFF000000u | rb | g;
}
static inline uint32_t cos_mix(uint32_t a, uint32_t b, float t) {
	return cos_mix_i(a, b, (int)(t * 256.0f));
}
static inline uint32_t cos_scale_rgb(uint32_t col, int s256) {
	if (s256 <= 0) return 0xFF000000u;
	unsigned r = (((col >> 16) & 255u) * (unsigned)s256) >> 8;
	unsigned g = (((col >> 8)  & 255u) * (unsigned)s256) >> 8;
	unsigned b = ((col         & 255u) * (unsigned)s256) >> 8;
	return 0xFF000000u | ((r > 255u ? 255u : r) << 16) | ((g > 255u ? 255u : g) << 8) | (b > 255u ? 255u : b);
}
static inline uint32_t cos_sat_add_px(uint32_t a, uint32_t b) {
	uint32_t rb = (a & 0x00FF00FFu) + (b & 0x00FF00FFu);
	uint32_t g  = (a & 0x0000FF00u) + (b & 0x0000FF00u);
	uint32_t c_rb = rb & 0x01000100u;
	uint32_t c_g  = g  & 0x00010000u;
	rb |= c_rb - (c_rb >> 8);
	g  |= c_g  - (c_g  >> 8);
	return 0xFF000000u | (rb & 0x00FF00FFu) | (g & 0x0000FF00u);
}
static inline uint32_t cos_sat_add_rgb(uint32_t o, unsigned dr, unsigned dg, unsigned db) {
	return cos_sat_add_px(o, (dr << 16) | (dg << 8) | db);
}
static inline uint32_t cos_scale_px_256(uint32_t l, uint32_t w256) {
	uint32_t rb = (((l & 0x00FF00FFu) * w256) >> 8) & 0x00FF00FFu;
	uint32_t g  = (((l & 0x0000FF00u) * w256) >> 8) & 0x0000FF00u;
	return rb | g;
}
static inline int cos_ifloor(float x) {
	int i = (int)x;
	return i - (x < (float)i);
}

#define COS_TRIG_N 4096
#define COS_TRIG_MASK (COS_TRIG_N - 1)
static float cos_sin_tab[COS_TRIG_N];
static uint16_t cos_glow_lut[1025];
static void cos_luts_init(void) {
	static bool ready;
	if (ready) return;
	ready = true;
	const double k = 2.0 * M_PI / COS_TRIG_N;
	for (int i = 0; i < COS_TRIG_N; i++) cos_sin_tab[i] = (float)sin((double)i * k);
	for (int i = 0; i <= 1024; i++) {
		double f = 1.0 - sqrt((double)i * (1.0 / 1024.0));
		cos_glow_lut[i] = (uint16_t)lround(f * f * 65535.0);
	}
}
static inline void cos_fast_sincos(float rad, float *sn, float *cn) {
	const float scale = (float)COS_TRIG_N / (2.0f * (float)M_PI);
	int idx = cos_ifloor(rad * scale) & COS_TRIG_MASK;
	*sn = cos_sin_tab[idx];
	*cn = cos_sin_tab[(idx + (COS_TRIG_N / 4)) & COS_TRIG_MASK];
}
static inline float cos_fast_sin(float rad) {
	const float scale = (float)COS_TRIG_N / (2.0f * (float)M_PI);
	return cos_sin_tab[cos_ifloor(rad * scale) & COS_TRIG_MASK];
}
static inline float cos_fast_asinf(float x) {
	float ax = fabsf(x);
	if (ax > 1.0f) ax = 1.0f;
	float r = (float)(M_PI * 0.5) - sqrtf(1.0f - ax) * (1.5707288f + ax * (-0.2121144f + ax * (0.0742610f - 0.0187293f * ax)));
	return x < 0.0f ? -r : r;
}
static inline float cos_fast_atan2f(float y, float x) {
	float ax = fabsf(x), ay = fabsf(y);
	if (ax == 0.0f && ay == 0.0f) return 0.0f;
	float a = (ax < ay ? ax : ay) / (ax < ay ? ay : ax);
	float s = a * a;
	float r = a * (0.9998660f + s * (-0.3302995f + s * (0.1801410f + s * (-0.0851330f + s * 0.0208351f))));
	if (ay > ax) r = (float)(M_PI * 0.5) - r;
	if (x < 0.0f) r = (float)M_PI - r;
	if (y < 0.0f) r = -r;
	return r;
}
static inline float cos_hash(int x, int y, unsigned s) {
	unsigned h = (unsigned)x * 374761393u + (unsigned)y * 668265263u + s * 2246822519u;
	h = (h ^ (h >> 13)) * 1274126177u; h ^= h >> 16;
	return (float)(h & 0xFFFFFFu) * (1.0f / 16777216.0f);
}
static float cos_vnoise(float x, float y, unsigned s, int per) {
	int xi = cos_ifloor(x), yi = cos_ifloor(y); float fx = x - (float)xi, fy = y - (float)yi;
	fx = fx * fx * (3.0f - 2.0f * fx); fy = fy * fy * (3.0f - 2.0f * fy);
	int x0 = xi % per; if (x0 < 0) x0 += per;
	int y0 = yi % per; if (y0 < 0) y0 += per;
	int x1 = x0 + 1 == per ? 0 : x0 + 1, y1 = y0 + 1 == per ? 0 : y0 + 1;
	float a = cos_hash(x0, y0, s), b = cos_hash(x1, y0, s), c = cos_hash(x0, y1, s), d = cos_hash(x1, y1, s);
	return cos_lerp(cos_lerp(a, b, fx), cos_lerp(c, d, fx), fy);
}
static float cos_fbm(float x, float y, unsigned s, int per) {
	float amp = .5f, sum = 0;
	for (int o = 0; o < 4; o++) { sum += amp * cos_vnoise(x, y, s + (unsigned)o * 17u, per); x *= 2.0f; y *= 2.0f; per *= 2; amp *= .5f; }
	return sum * (1.0f / .9375f);
}

// --- layer primitives (the layer starts black; everything composites additively) ---
static inline void cos_add(struct ca *c, uint32_t *p, int x, int y, uint32_t rgb, float a) {
	if ((unsigned)x >= (unsigned)c->W || (unsigned)y >= (unsigned)c->H || a <= 0.0f) return;
	if (a > 1.0f) a = 1.0f;
	unsigned ia = (unsigned)(a * 256.0f);
	uint32_t *d = &p[(size_t)y * c->W + x];
	*d = cos_sat_add_rgb(*d, (((rgb >> 16) & 255u) * ia) >> 8, (((rgb >> 8) & 255u) * ia) >> 8, ((rgb & 255u) * ia) >> 8);
}
static void cos_glow(struct ca *c, uint32_t *p, double cx, double cy, double radius, uint32_t rgb, float intensity) {
	if (intensity <= 0.0f) return;
	if (radius < .6) { cos_add(c, p, (int)cx, (int)cy, rgb, intensity); return; }
	if (radius > 90.0) radius = 90.0;
	int y0 = (int)floor(cy - radius), y1 = (int)ceil(cy + radius);
	if (y1 < 0 || y0 >= c->H) return;
	if (y0 < 0) y0 = 0;
	if (y1 >= c->H) y1 = c->H - 1;
	int x_lo = (int)floor(cx - radius), x_hi = (int)ceil(cx + radius);
	if (x_hi < 0 || x_lo >= c->W) return;
	cos_luts_init();
	float fcx = (float)cx, fcy = (float)cy, fr = (float)radius;
	float r2 = fr * fr, inv_r2_1024 = 1024.0f / r2;
	uint32_t scale256 = (uint32_t)(intensity * 256.0f);
	if (!scale256) return;
	unsigned rr = (rgb >> 16) & 255u, gg = (rgb >> 8) & 255u, bb = rgb & 255u;
	int W = c->W;
	for (int y = y0; y <= y1; y++) {
		float dy = (float)y - fcy, dy2 = dy * dy;
		if (dy2 >= r2) continue;
		float dx_max = sqrtf(r2 - dy2);
		int x0 = (int)ceilf(fcx - dx_max), x1 = (int)floorf(fcx + dx_max);
		if (x0 < 0) x0 = 0;
		if (x1 >= W) x1 = W - 1;
		uint32_t *row = p + (size_t)y * W;
		float dx = (float)x0 - fcx;
		for (int x = x0; x <= x1; x++, dx += 1.0f) {
			float u = (dx * dx + dy2) * inv_r2_1024;
			if (u >= 1024.0f) continue;
			unsigned ia = ((uint32_t)cos_glow_lut[(unsigned)u] * scale256) >> 16;
			if (!ia) continue;
			if (ia > 256u) ia = 256u;
			row[x] = cos_sat_add_rgb(row[x], (rr * ia) >> 8, (gg * ia) >> 8, (bb * ia) >> 8);
		}
	}
}
static void cos_line(struct ca *c, uint32_t *p, double x0, double y0, double x1, double y1, uint32_t rgb, float a) {
	if (a <= 0.0f) return;
	double dx = x1 - x0, dy = y1 - y0, len = fmax(fabs(dx), fabs(dy));
	if (len > 4000.0) return;
	if (a > 1.0f) a = 1.0f;
	unsigned ia = (unsigned)(a * 256.0f);
	unsigned dr = (((rgb >> 16) & 255u) * ia) >> 8;
	unsigned dg = (((rgb >> 8)  & 255u) * ia) >> 8;
	unsigned db = ((rgb         & 255u) * ia) >> 8;
	int n = (int)len + 1;
	double sx = dx / n, sy = dy / n, fx = x0, fy = y0;
	unsigned W = (unsigned)c->W, H = (unsigned)c->H;
	for (int i = 0; i <= n; i++) {
		int ix = (int)fx, iy = (int)fy;
		if ((unsigned)ix < W && (unsigned)iy < H) {
			uint32_t *d = &p[(size_t)iy * W + ix];
			*d = cos_sat_add_rgb(*d, dr, dg, db);
		}
		fx += sx; fy += sy;
	}
}

// --- state upkeep ---
static void cos_free(struct ca *c) {
	free(c->cs.dens); free(c->cs.hmap); free(c->cs.cmap); free(c->cs.cont_map);
	free(c->cs.hmap_u16); free(c->cs.cmap_u8);
	free(c->cs.layer); free(c->cs.wx); free(c->cs.wy); free(c->cs.wb); free(c->cs.wdist);
	free(c->cs.gas); free(c->cs.planet_px);
	c->cs.gas = NULL; c->cs.gas_n = 0;
	c->cs.dens = NULL; c->cs.hmap = NULL; c->cs.cmap = NULL; c->cs.cont_map = NULL;
	c->cs.hmap_u16 = NULL; c->cs.cmap_u8 = NULL;
	c->cs.layer = NULL; c->cs.wx = c->cs.wy = c->cs.wb = c->cs.wdist = NULL;
	c->cs.planet_px = NULL; c->cs.planet_n = c->cs.planet_cap = 0; c->cs.planet_r = 0;
	c->cs.dw = c->cs.dh = 0; c->cs.layer_n = 0; c->cs.noise_seed = 0;
}

static float cos_dens_at(const struct cosmos *cs, float u, float v) { // bilinear, wrapped; u,v in turns
	if (!cs->dens || cs->dw < 2 || cs->dh < 2) return 0;
	float x = (u - (float)cos_ifloor(u)) * (float)cs->dw, y = (v - (float)cos_ifloor(v)) * (float)cs->dh;
	int x0 = (int)x; if (x0 >= cs->dw) x0 = 0;
	int y0 = (int)y; if (y0 >= cs->dh) y0 = 0;
	int x1 = x0 + 1 == cs->dw ? 0 : x0 + 1, y1 = y0 + 1 == cs->dh ? 0 : y0 + 1;
	float fx = x - (float)x0, fy = y - (float)y0;
	const float *r0 = cs->dens + (size_t)y0 * cs->dw, *r1 = cs->dens + (size_t)y1 * cs->dw;
	return cos_lerp(cos_lerp(r0[x0], r0[x1], fx), cos_lerp(r1[x0], r1[x1], fx), fy);
}
static float cos_dens_norm(const struct cosmos *cs, float u, float v) { // 0..1, centred on the field's own average
	float d = cos_dens_at(cs, u, v);
	return cos_clamp((d - cs->dmean) / (cs->dscale + .02f) * .5f + .5f, 0, 1);
}

static void cos_build_maps(struct ca *c) {
	struct cosmos *cs = &c->cs;
	if (!cs->hmap) cs->hmap = malloc(sizeof(float) * COS_MAP_W * COS_MAP_H);
	if (!cs->cmap) cs->cmap = malloc(sizeof(float) * COS_MAP_W * COS_MAP_H);
	if (!cs->cont_map) cs->cont_map = malloc(sizeof(float) * COS_MAP_W * COS_MAP_H);
	if (!cs->hmap_u16) cs->hmap_u16 = malloc(sizeof(uint16_t) * COS_MAP_W * COS_MAP_H);
	if (!cs->cmap_u8) cs->cmap_u8 = malloc(sizeof(uint8_t) * COS_MAP_W * COS_MAP_H);
	if (!cs->hmap || !cs->cmap || !cs->cont_map || !cs->hmap_u16 || !cs->cmap_u8) return;
	if (cs->noise_seed != cs->seed || !cs->noise_seed) {
		for (int y = 0; y < COS_MAP_H; y++) {
			float v = (float)y / COS_MAP_H;
			for (int x = 0; x < COS_MAP_W; x++) {
				float u = (float)x / COS_MAP_W;
				int idx = y * COS_MAP_W + x;
				cs->cont_map[idx] = cos_fbm(u * 8.0f, v * 4.0f, cs->seed, 8);
				float cl = cos_fbm(u * 12.0f, v * 6.0f, cs->seed ^ 0x5bd1e995u, 12);
				cs->cmap[idx] = cl;
				if (cl > .58f) {
					float ca = (cl - .58f) * 3.0f;
					if (ca > .75f) ca = .75f;
					cs->cmap_u8[idx] = (uint8_t)(ca * 256.0f);
				} else {
					cs->cmap_u8[idx] = 0;
				}
			}
		}
		cs->noise_seed = cs->seed ? cs->seed : 1;
	}
	float inv_scale = 0.5f / (cs->dscale + .02f);
	for (int y = 0; y < COS_MAP_H; y++) {
		float v = (float)y / COS_MAP_H;
		for (int x = 0; x < COS_MAP_W; x++) {
			float u = (float)x / COS_MAP_W;
			int idx = y * COS_MAP_W + x;
			float d = cos_dens_at(cs, u, v);
			float live = cos_clamp((d - cs->dmean) * inv_scale + .5f, 0.0f, 1.0f);
			float h = cos_clamp(.62f * cs->cont_map[idx] + .38f * live, 0.0f, 1.0f);
			cs->hmap[idx] = h;
			int hi = (int)(h * 511.0f);
			cs->hmap_u16[idx] = (uint16_t)(hi < 0 ? 0 : hi > 511 ? 511 : hi);
		}
	}
}
static void cos_build_web(struct ca *c) {
	struct cosmos *cs = &c->cs;
	free(cs->wx); free(cs->wy); free(cs->wb); free(cs->wdist);
	cs->wx = malloc(sizeof(float) * COS_WEB_GALAXIES); cs->wy = malloc(sizeof(float) * COS_WEB_GALAXIES);
	cs->wb = malloc(sizeof(float) * COS_WEB_GALAXIES); cs->wdist = malloc(sizeof(float) * COS_WEB_GALAXIES);
	if (!cs->wx || !cs->wy || !cs->wb || !cs->wdist) return;
	float nx[COS_WEB_NODES], ny[COS_WEB_NODES]; int ea[COS_WEB_NODES * 2], eb[COS_WEB_NODES * 2], ne = 0;
	unsigned s = cs->seed ^ 0xC05305u;
	for (int i = 0; i < COS_WEB_NODES; i++) { nx[i] = cos_hash(i, 1, s) * 2 - 1; ny[i] = cos_hash(i, 2, s) * 2 - 1; }
	for (int i = 0; i < COS_WEB_NODES; i++) { // each node links to its two nearest neighbours: filaments
		int best[2] = {-1, -1}; float bd[2] = {1e9f, 1e9f};
		for (int j = 0; j < COS_WEB_NODES; j++) if (j != i) {
			float d = hypotf(nx[i] - nx[j], ny[i] - ny[j]);
			if (d < bd[0]) { bd[1] = bd[0]; best[1] = best[0]; bd[0] = d; best[0] = j; } else if (d < bd[1]) { bd[1] = d; best[1] = j; }
		}
		for (int k = 0; k < 2 && ne < COS_WEB_NODES * 2; k++) if (best[k] >= 0) { ea[ne] = i; eb[ne] = best[k]; ne++; }
	}
	cs->nnodes = COS_WEB_NODES; cs->nedges = ne;
	for (int i = 0; i < COS_WEB_NODES; i++) { cs->nodex[i] = nx[i]; cs->nodey[i] = ny[i]; }
	for (int e = 0; e < ne; e++) { cs->edge_a[e] = ea[e]; cs->edge_b[e] = eb[e]; }
	for (int g = 0; g < COS_WEB_GALAXIES; g++) {
		float jx = (cos_hash(g, 3, s) + cos_hash(g, 4, s) + cos_hash(g, 5, s) - 1.5f) * .09f, jy = (cos_hash(g, 6, s) + cos_hash(g, 7, s) + cos_hash(g, 8, s) - 1.5f) * .09f;
		if (cos_hash(g, 9, s) < .12f) { cs->wx[g] = cos_hash(g, 10, s) * 2 - 1; cs->wy[g] = cos_hash(g, 11, s) * 2 - 1; }
		else { int e = (int)(cos_hash(g, 12, s) * ne) % ne; float t = cos_hash(g, 13, s);
			cs->wx[g] = cos_lerp(nx[ea[e]], nx[eb[e]], t) + jx; cs->wy[g] = cos_lerp(ny[ea[e]], ny[eb[e]], t) + jy; }
		cs->wb[g] = .25f + cos_hash(g, 14, s) * .75f;
		cs->wdist[g] = hypotf(cs->wx[g], cs->wy[g]);
	}
}
static void cosmos_rebuild(struct ca *c) { cos_build_maps(c); cos_build_web(c); c->cs.nstars = 0; c->cs.star_next = 0; c->cs.uni_t = 0; }

// Called every simulation step: time-average the live cells so the cosmos reflects what the automaton has been doing.
static void cosmos_observe(struct ca *c) {
	struct cosmos *cs = &c->cs;
	if (c->volume || c->depth != 1) return;
	if (cs->dw != c->cols || cs->dh != c->rows || !cs->dens) {
		// A rule change resizes the grid: resample the history instead of restarting it, so the land does not jump.
		float *d = calloc((size_t)c->cols * c->rows, sizeof(float)); if (!d) return;
		for (int y = 0; y < c->rows; y++) for (int x = 0; x < c->cols; x++)
			d[y * c->cols + x] = cs->dens ? cos_dens_at(cs, (x + .5f) / c->cols, (y + .5f) / c->rows) : c->grid[y * c->cols + x];
		free(cs->dens); cs->dens = d; cs->dw = c->cols; cs->dh = c->rows;
	}
	double sum = 0, sq = 0; int n = c->cols * c->rows;
	for (int i = 0; i < n; i++) { cs->dens[i] = cs->dens[i] * .92f + c->grid[i] * .08f; sum += cs->dens[i]; }
	float mean = (float)(sum / n);
	for (int i = 0; i < n; i++) { float d = cs->dens[i] - mean; sq += d * d; }
	cs->dmean = mean; cs->dscale = sqrtf((float)(sq / n)) * 2.5f;
	if (++cs->obs % 20 == 0 || !cs->hmap) cos_build_maps(c);
}

static float cos_gas(const struct cosmos *cs, float u, float v, uint32_t seed);

// --- zoom clock ---
static void cos_view(double zoom, int k, double *scale, double *weight) {
	double d = zoom - k, ad = fabs(d);
	*weight = ad >= 1 ? 0 : (1 - ad) * (1 - ad) * (3 - 2 * (1 - ad));
	*scale = exp2(-2.0 * d);
}
static void cosmos_goto(struct cosmos *cs, int phase) { cs->target = phase < 0 ? 0 : phase >= COS_PHASES ? COS_PHASES - 1 : phase; cs->auto_zoom = false; }
static void cosmos_advance(struct ca *c, double dt) {
	struct cosmos *cs = &c->cs;
	if (dt > .25) dt = .25;
	cs->t += dt;
	if (cs->zoom > 5.5) cs->uni_t += dt; else if (cs->zoom < 4.5) cs->uni_t = 0;
	double step = dt * cs->speed;
	if (!cs->auto_zoom) { // glide to a requested phase, then hold
		double to = cs->target, d = to - cs->zoom, m = 1.6 * step;
		cs->zoom = fabs(d) <= m ? to : cs->zoom + (d > 0 ? m : -m);
	} else if (cs->dwell > 0) cs->dwell -= step;
	else if (cs->dir > 0) {
		double old = cs->zoom, now = old + step / COS_TRANSIT_S;
		int k = (int)floor(old) + 1;
		if (now >= k) { now = k; cs->dwell = k >= COS_PHASES - 1 ? COS_FINAL_DWELL_S : COS_DWELL_S; if (k >= COS_PHASES - 1) cs->dir = -1; }
		cs->zoom = now;
	} else {
		cs->zoom -= step / COS_REWIND_S * (COS_PHASES - 1);
		if (cs->zoom <= 0) { cs->zoom = 0; cs->dir = 1; cs->dwell = COS_DWELL_S; }
	}
	if (cs->zoom < 0) cs->zoom = 0;
	if (cs->zoom > COS_PHASES - 1) cs->zoom = COS_PHASES - 1;
	// Stars condense out of dense gas only while the star phase is on screen.
	if (cs->zoom > 3.3 && cs->zoom < 4.8 && cs->dens) {
		for (int attempt = 0; attempt < 3; attempt++) {
			float u = (rnd(c) % 10000) / 10000.f, v = (rnd(c) % 10000) / 10000.f;
			float g = cos_gas(cs, u, v, cs->seed);
			if (g > .5f) {
				struct cosmos_star *s = &cs->stars[cs->star_next % COS_STARS];
				*s = (struct cosmos_star){ u, v, .35f + (rnd(c) % 1000) / 1540.f, cs->t };
				cs->star_next++; if (cs->nstars < COS_STARS) cs->nstars++;
			}
		}
	} else if (cs->zoom < 3.0) { cs->nstars = 0; cs->star_next = 0; }
}

// --- phases (s = scale about the screen centre; layer is black on entry) ---
static void cos_cells(struct ca *c, uint32_t *p, double s) {
	const struct cosmos *cs = &c->cs; (void)cs;
	double sp = cell_px(c) * s; if (sp < 1.4) return;
	int r = (int)(sp / 2 - 2 * s);
	int gx0 = (int)floor(c->cols / 2.0 - (c->W / 2.0) / sp) - 1, gx1 = (int)ceil(c->cols / 2.0 + (c->W / 2.0) / sp) + 1;
	int gy0 = (int)floor(c->rows / 2.0 - (c->H / 2.0) / sp) - 1, gy1 = (int)ceil(c->rows / 2.0 + (c->H / 2.0) / sp) + 1;
	for (int gy = gy0; gy <= gy1; gy++) for (int gx = gx0; gx <= gx1; gx++) {
		int col = ((gx % c->cols) + c->cols) % c->cols, row = ((gy % c->rows) + c->rows) % c->rows, i = row * c->cols + col;
		if (!c->grid[i]) continue;
		double x = c->W / 2.0 + (gx - c->cols / 2.0 + .5) * sp, y = c->H / 2.0 + (gy - c->rows / 2.0 + .25) * sp;
		if (r >= 3) cube(c, p, (int)x, (int)y, r, c->age[i]);
		else cos_add(c, p, (int)x, (int)y, 0xFFE8EEF8, .9f);
	}
}
static void cos_geometry(struct ca *c, uint32_t *p, double s) {
	// Wider than the cell lattice so the torus does not visibly repeat across the screen at full weight.
	double sp = cell_px(c) * .8 * s; if (sp < 3) return;
	int gx0 = (int)floor(c->cols / 2.0 - (c->W / 2.0) / sp) - 1, gx1 = (int)ceil(c->cols / 2.0 + (c->W / 2.0) / sp) + 1;
	int gy0 = (int)floor(c->rows / 2.0 - (c->H / 2.0) / sp) - 1, gy1 = (int)ceil(c->rows / 2.0 + (c->H / 2.0) / sp) + 1;
#define LIVE(X, Y) (c->grid[((((Y) % c->rows) + c->rows) % c->rows) * c->cols + ((((X) % c->cols) + c->cols) % c->cols)])
#define SX(X) (c->W / 2.0 + ((X) - c->cols / 2.0 + .5) * sp)
#define SY(Y) (c->H / 2.0 + ((Y) - c->rows / 2.0 + .5) * sp)
	for (int gy = gy0; gy <= gy1; gy++) for (int gx = gx0; gx <= gx1; gx++) {
		if (!LIVE(gx, gy)) continue;
		double x = SX(gx), y = SY(gy);
		if (LIVE(gx + 1, gy + 1) && LIVE(gx + 1, gy) && LIVE(gx, gy + 1)) // 2x2 live block: a filled face
			quad(c, p, (int[]){(int)x, (int)SX(gx + 1), (int)SX(gx + 1), (int)x}, (int[]){(int)y, (int)y, (int)SY(gy + 1), (int)SY(gy + 1)}, 0xFF26385C);
		static const int nb[4][2] = {{1, 0}, {0, 1}, {1, 1}, {1, -1}};
		for (int k = 0; k < 4; k++) if (LIVE(gx + nb[k][0], gy + nb[k][1]))
			cos_line(c, p, x, y, SX(gx + nb[k][0]), SY(gy + nb[k][1]), 0xFFB4C8EC, .95f);
	}
	for (int gy = gy0; gy <= gy1; gy++) for (int gx = gx0; gx <= gx1; gx++) if (LIVE(gx, gy))
		cos_glow(c, p, SX(gx), SY(gy), fmax(2.5, sp * .38), 0xFFEAF1FF, 1.f);
#undef LIVE
#undef SX
#undef SY
}
static uint32_t cos_terrain_lut[512];
static void cos_terrain_lut_init(void) {
	static bool ready; if (ready) return; ready = true;
	for (int i = 0; i < 512; i++) {
		float h = (float)i / 511.0f;
		uint32_t col;
		if (h < COS_SEA) col = cos_mix(0xFF0A1E46, 0xFF2A5C96, cos_clamp((h - .25f) / (COS_SEA - .25f), 0, 1));
		else if (h < COS_SEA + .04f) col = 0xFFC2B68A;
		else if (h < .70f) col = cos_mix(0xFF4F7A55, 0xFF2F5B3F, (h - COS_SEA) / .18f);
		else if (h < .82f) col = cos_mix(0xFF7A6E62, 0xFF9A9088, (h - .70f) / .12f);
		else col = 0xFFF0F4F8;
		cos_terrain_lut[i] = col;
	}
}
static inline uint32_t cos_terrain_fast(float h, float shade) {
	int idx = (int)(h * 511.0f);
	if (idx < 0) idx = 0; else if (idx > 511) idx = 511;
	int s256 = (int)(cos_clamp(shade, 0.0f, 1.25f) * 256.0f);
	return cos_scale_rgb(cos_terrain_lut[idx], s256);
}
static void cos_land(struct ca *c, uint32_t *p, double s) {
	const struct cosmos *cs = &c->cs; if (!cs->hmap) return;
	cos_terrain_lut_init();
	cos_luts_init();
	enum { N = 64 };
	float hh[(N + 1) * (N + 1)], vh[(N + 1) * (N + 1)];
	int px_tab[(N + 1) * (N + 1)], py_tab[(N + 1) * (N + 1)];
	double tw = c->W * 1.1 / N * s, th = tw * .5, hz = tw * 4.5, cx = c->W / 2.0, cy = c->H * .52;
	double htw = tw * 0.5, hth = th * 0.5;
	for (int j = 0; j <= N; j++) {
		int my = (j % N) * COS_MAP_H / N;
		for (int i = 0; i <= N; i++) {
			int mx = (i % N) * COS_MAP_W / N;
			float h = cs->hmap[my * COS_MAP_W + mx];
			float v = h > COS_SEA ? h : COS_SEA;
			int idx = j * (N + 1) + i;
			hh[idx] = h; vh[idx] = v;
			px_tab[idx] = (int)(cx + (i - j) * htw);
			py_tab[idx] = (int)(cy + (i + j - N) * hth - (v - COS_SEA) * hz);
		}
	}
	int settle_r = (int)fmax(1.0, tw * .22);
	int settle_dy = (int)(tw * .25);
	float t17 = (float)cs->t * 1.7f;
	for (int d = 0; d <= 2 * N - 2; d++) {
		int i0 = d - (N - 1) > 0 ? d - (N - 1) : 0;
		int i1 = d < N - 1 ? d : N - 1;
		for (int i = i0; i <= i1; i++) {
			int j = d - i;
			int idx00 = j * (N + 1) + i, idx10 = idx00 + 1, idx01 = idx00 + (N + 1), idx11 = idx01 + 1;
			float h = (hh[idx00] + hh[idx10] + hh[idx11] + hh[idx01]) * .25f;
			float slope = (vh[idx10] - vh[idx01]) * 5.f;
			uint32_t col = cos_terrain_fast(h, .78f + slope * .35f + (h < COS_SEA ? .06f * cos_fast_sin(t17 + i * .9f + j * .6f) : 0.0f));
			int xs[4] = { px_tab[idx00], px_tab[idx10], px_tab[idx11], px_tab[idx01] };
			int ys[4] = { py_tab[idx00], py_tab[idx10], py_tab[idx11], py_tab[idx01] };
			quad(c, p, xs, ys, col);
			if (h > COS_SEA + .05f) {
				int ci = (i * c->cols / N) % c->cols, cj = (j * c->rows / N) % c->rows;
				if (c->grid[cj * c->cols + ci])
					cube(c, p, (xs[0] + xs[2]) >> 1, ((ys[0] + ys[2]) >> 1) - settle_dy, settle_r, c->age[cj * c->cols + ci]);
			}
		}
	}
}
static bool cos_planet_prepare(struct ca *c, int R, int step) {
	struct cosmos *cs = &c->cs;
	if (cs->planet_px && cs->planet_w == c->W && cs->planet_h == c->H && cs->planet_r == R && cs->planet_step == step)
		return true;
	int cx = c->W / 2, cy = c->H / 2;
	int lim = (int)(R * 1.2f);
	int y0 = cy - lim, y1 = cy + lim;
	if (y0 < 0) y0 = 0;
	if (y1 >= c->H) y1 = c->H - 1;
	// Align to step grid starting from (cy - lim) so sample coordinates match the exact raster grid.
	int y_start = cy - lim;
	if (y_start < 0) y_start += ((-y_start + step - 1) / step) * step;
	int x_base = cx - lim;
	int x_start0 = x_base < 0 ? x_base + ((-x_base + step - 1) / step) * step : x_base;
	size_t est = (size_t)((lim * 2 / step + 4)) * (size_t)((lim * 2 / step + 4));
	if (cs->planet_cap < est) {
		struct cos_planet_px *np = malloc(est * sizeof(*np));
		if (!np) return false;
		free(cs->planet_px);
		cs->planet_px = np; cs->planet_cap = est;
	}
	float inv_R = 1.0f / (float)R;
	float tilt = .4f, ct = cosf(tilt), st = sinf(tilt);
	const float lx = -.55f, ly = -.45f, lz = .70f, inv_ln = 1.0f / sqrtf(lx * lx + ly * ly + lz * lz);
	const float inv_2pi = 1.0f / (2.0f * (float)M_PI), inv_pi = 1.0f / (float)M_PI;
	size_t count = 0;
	for (int y = y_start; y <= y1; y += step) {
		float dy = (float)(y - cy) * inv_R, dy2 = dy * dy;
		if (dy2 > 1.17f) continue;
		float dx_max = sqrtf(1.17f - dy2) * (float)R;
		int xa = (int)floorf((float)cx - dx_max), xb = (int)ceilf((float)cx + dx_max);
		if (xa < x_start0) xa = x_start0;
		else {
			int rem = (xa - x_base) % step;
			if (rem < 0) rem += step;
			if (rem) xa += step - rem;
		}
		if (xb >= c->W) xb = c->W - 1;
		for (int x = xa; x <= xb; x += step) {
			float dx = (float)(x - cx) * inv_R, r2 = dx * dx + dy2;
			if (r2 > 1.17f) continue;
			struct cos_planet_px px;
			px.off = (uint32_t)((size_t)y * c->W + x);
			if (r2 <= 1.0f) {
				float nz = sqrtf(1.0f - r2), ny = -dy, nx = dx;
				float shade = (nx * lx + ny * ly + nz * lz) * inv_ln;
				if (shade < 0.0f) shade = 0.0f;
				float py = ny * ct - nz * st, pz = ny * st + nz * ct;
				if (py < -1.0f) py = -1.0f; else if (py > 1.0f) py = 1.0f;
				float lon = cos_fast_atan2f(nx, pz) * inv_2pi;
				if (lon < 0.0f) lon += 1.0f;
				float lat = cos_fast_asinf(py);
				float alat = fabsf(lat);
				int my = (int)((.5f - lat * inv_pi) * COS_MAP_H);
				if (my < 0) my = 0; else if (my >= COS_MAP_H) my = COS_MAP_H - 1;
				float pf = cos_clamp((alat - 1.0f) * 2.5f, 0.0f, 1.0f);
				float ice = cos_clamp((alat - 1.18f) * 5.0f, 0.0f, 1.0f);
				float ck = (.15f + shade) * sqrtf(1.0f - py * py);
				px.lon_u16 = (uint16_t)((unsigned)(lon * 65536.0f) & 0xFFFFu);
				px.my = (uint8_t)my;
				px.shade_u8 = (uint8_t)cos_clamp(shade * 255.0f, 0.0f, 255.0f);
				px.pf2_u8 = (uint8_t)(pf * pf * 255.0f);
				px.ice_u8 = (uint8_t)(ice * 255.0f);
				px.cloud_k_u8 = (uint8_t)cos_clamp(ck * 255.0f, 0.0f, 255.0f);
				float gyf = cos_clamp(.5f - lat * inv_pi, 0.0f, 0.9999f);
				px.gy_frac = (uint8_t)(gyf * 255.0f);
				uint32_t step_bits = ((uint32_t)(x + 1 < c->W) | ((uint32_t)(y + 1 < c->H) << 1)) << 24;
				px.col_aux = (cos_mix(0xFF1A2230, 0xFFC9D6E6, fminf(1.0f, .2f + shade)) & 0x00FFFFFFu) | step_bits;
			} else {
				float rim = 1.0f - (sqrtf(r2) - 1.0f) * (1.0f / .17f);
				float dl = (dx * lx - dy * ly) * inv_ln + .3f;
				float lit = .25f + .75f * (dl > 0.0f ? dl : 0.0f);
				float a = cos_clamp(rim * rim * .55f * lit, 0.0f, 1.0f);
				unsigned ia = (unsigned)(a * 256.0f);
				uint32_t step_bits = ((uint32_t)(x + 1 < c->W) | ((uint32_t)(y + 1 < c->H) << 1)) << 24;
				px.my = 0xFF;
				px.lon_u16 = 0; px.shade_u8 = 0; px.pf2_u8 = 0; px.ice_u8 = 0; px.cloud_k_u8 = 0; px.gy_frac = 0;
				px.col_aux = step_bits | (((0x4Fu * ia) >> 8) << 16) | (((0x8Cu * ia) >> 8) << 8) | ((0xFFu * ia) >> 8);
			}
			cs->planet_px[count++] = px;
		}
	}
	cs->planet_n = count;
	cs->planet_w = c->W; cs->planet_h = c->H; cs->planet_r = R; cs->planet_step = step;
	return true;
}
static void cos_planet(struct ca *c, uint32_t *p, double s) {
	struct cosmos *cs = &c->cs; if (!cs->hmap_u16 || !cs->cmap_u8) return;
	int R = (int)(fmin(c->W, c->H) * .27 * s); if (R < 2) return;
	int step = R > 200 ? 2 : 1;
	cos_terrain_lut_init();
	if (!cos_planet_prepare(c, R, step)) return;
	double rot = cs->t * .05; rot -= floor(rot);
	uint16_t rot_u16 = (uint16_t)((unsigned)(rot * 65536.0) & 0xFFFFu);
	unsigned cloud_shift = (unsigned)(cs->t * 1.5) & (COS_MAP_W - 1);
	int W = c->W, cols = c->cols, rows = c->rows;
	const uint16_t *hmap_u16 = cs->hmap_u16;
	const uint8_t *cmap_u8 = cs->cmap_u8;
	const uint8_t *grid = c->grid;
	const struct cos_planet_px *list = cs->planet_px;
	size_t n = cs->planet_n;
	for (size_t i = 0; i < n; i++) {
		const struct cos_planet_px *px = &list[i];
		uint32_t off = px->off;
		uint32_t sbits = px->col_aux >> 24;
		if (px->my == 0xFF) {
			uint32_t add = px->col_aux & 0x00FFFFFFu;
			if (!add) continue;
			if (step == 1) {
				p[off] = cos_sat_add_px(p[off], add);
			} else if (sbits == 3u) {
				p[off]         = cos_sat_add_px(p[off], add);
				p[off + 1]     = cos_sat_add_px(p[off + 1], add);
				p[off + W]     = cos_sat_add_px(p[off + W], add);
				p[off + W + 1] = cos_sat_add_px(p[off + W + 1], add);
			} else {
				p[off] = cos_sat_add_px(p[off], add);
				if (sbits & 1u) p[off + 1] = cos_sat_add_px(p[off + 1], add);
				if (sbits & 2u) {
					p[off + W] = cos_sat_add_px(p[off + W], add);
					if (sbits & 1u) p[off + W + 1] = cos_sat_add_px(p[off + W + 1], add);
				}
			}
			continue;
		}
		uint16_t lon = (uint16_t)(px->lon_u16 + rot_u16);
		unsigned mx = lon >> 8;
		unsigned row_off = (unsigned)px->my * COS_MAP_W;
		int lut_idx = (int)hmap_u16[row_off + mx];
		if (px->pf2_u8) {
			lut_idx += ((307 - lut_idx) * (int)px->pf2_u8) >> 8;
			if (lut_idx < 0) lut_idx = 0; else if (lut_idx > 511) lut_idx = 511;
		}
		int sh256 = 20 + (int)px->shade_u8;
		uint32_t col = cos_scale_rgb(cos_terrain_lut[lut_idx], sh256);
		if (px->ice_u8) col = cos_mix_i(col, px->col_aux | 0xFF000000u, px->ice_u8);
		uint8_t ca = cmap_u8[row_off + ((mx + cloud_shift) & (COS_MAP_W - 1))];
		if (ca) {
			int ct = ((unsigned)ca * (unsigned)px->cloud_k_u8) >> 8;
			col = cos_mix_i(col, 0xFFF4F7FB, ct);
		}
		if (px->shade_u8 < 10 && lut_idx > 266) {
			int gx = (int)(((uint32_t)lon * (uint32_t)cols) >> 16);
			int gy = (int)(((uint32_t)px->gy_frac * (uint32_t)rows) >> 8);
			if (gy >= rows) gy = rows - 1;
			if (grid[gy * cols + gx]) col = 0xFFFFD98A;
		}
		if (step == 1) {
			p[off] = col;
		} else if (sbits == 3u) {
			p[off] = col; p[off + 1] = col;
			p[off + W] = col; p[off + W + 1] = col;
		} else {
			p[off] = col;
			if (sbits & 1u) p[off + 1] = col;
			if (sbits & 2u) {
				p[off + W] = col;
				if (sbits & 1u) p[off + W + 1] = col;
			}
		}
	}
}
static float cos_gas_w(const struct cosmos *cs, float u, float v, uint32_t seed, float dens_weight) {
	float n = cos_fbm(u * 5.0f + (float)cs->t * .004f, v * 3.0f, seed ^ 0x9e3779b9u, 5);
	return cos_clamp(.85f * n + dens_weight * cos_dens_norm(cs, u, v) - .22f, 0.0f, 1.0f);
}
static float cos_gas(const struct cosmos *cs, float u, float v, uint32_t seed) { return cos_gas_w(cs, u, v, seed, .3f); }
static inline float cos_hash_pre(unsigned hx, unsigned hy) {
	unsigned h = (hx + hy);
	h = (h ^ (h >> 13)) * 1274126177u; h ^= h >> 16;
	return (float)(h & 0xFFFFFFu) * (1.0f / 16777216.0f);
}
// Gas is sampled every 12 px and bilinearly upsampled scanline-sequentially in 16.16 fixed point with a 256-entry LUT.
static void cos_gas_draw(struct ca *c, uint32_t *p, double wide, double tall, uint32_t seed, float dens_weight, uint32_t c0, uint32_t c1, float gain) {
	const struct cosmos *cs = &c->cs; const int step = 12;
	int gw = c->W / step + 2, gh = c->H / step + 2; size_t need = (size_t)gw * gh;
	if (c->cs.gas_n < need) { free(c->cs.gas); c->cs.gas = malloc(sizeof(float) * need); c->cs.gas_n = c->cs.gas ? need : 0; }
	float *f = c->cs.gas; if (!f) return;
	uint32_t gas_lut[256];
	for (int i = 0; i < 256; i++) {
		float g = (float)i * (1.0f / 255.0f);
		if (g < .1f) { gas_lut[i] = 0; continue; }
		uint32_t col = cos_mix(c0, c1, cos_clamp(g * 1.3f - .3f, 0.0f, 1.0f));
		float a = g * g * gain; if (a > 1.0f) a = 1.0f;
		unsigned ia = (unsigned)(a * 256.0f);
		gas_lut[i] = ((((col >> 16) & 255u) * ia) >> 8) << 16 |
		             ((((col >> 8)  & 255u) * ia) >> 8) << 8  |
		             (((col         & 255u) * ia) >> 8);
	}
	float inv_wide = (float)(1.0 / wide), inv_tall = (float)(1.0 / tall);
	float hw = (float)c->W * 0.5f, hh = (float)c->H * 0.5f;
	float t_shift = (float)cs->t * .004f;
	uint32_t fbm_seed = seed ^ 0x9e3779b9u;
	bool use_dens = dens_weight > 0.0f && cs->dens && cs->dw >= 2 && cs->dh >= 2;
	float dens_inv = use_dens ? (0.5f / (cs->dscale + .02f)) : 0.0f;
	// Precompute X-axis FBM lattice terms once per column (gw times instead of gw*gh times).
	enum { MAX_GW = 1024 };
	if (gw <= MAX_GW) {
		unsigned hx0[4][MAX_GW], hx1[4][MAX_GW];
		float fx_tab[4][MAX_GW];
		int dx0_tab[MAX_GW], dx1_tab[MAX_GW];
		float dfx_tab[MAX_GW];
		for (int i = 0; i < gw; i++) {
			float u = ((float)(i * step) - hw) * inv_wide + .5f;
			float bx = u * 5.0f + t_shift;
			for (int o = 0; o < 4; o++) {
				int per = 5 << o;
				float x = bx * (float)(1 << o);
				int xi = cos_ifloor(x);
				float fx = x - (float)xi;
				fx = fx * fx * (3.0f - 2.0f * fx);
				int x0 = xi % per; if (x0 < 0) x0 += per;
				int x1 = x0 + 1 == per ? 0 : x0 + 1;
				hx0[o][i] = (unsigned)x0 * 374761393u;
				hx1[o][i] = (unsigned)x1 * 374761393u;
				fx_tab[o][i] = fx;
			}
			if (use_dens) {
				float dx = (u - (float)cos_ifloor(u)) * (float)cs->dw;
				int x0 = (int)dx; if (x0 >= cs->dw) x0 = 0;
				dx0_tab[i] = x0;
				dx1_tab[i] = x0 + 1 == cs->dw ? 0 : x0 + 1;
				dfx_tab[i] = dx - (float)x0;
			}
		}
		const float fbm_scale = 0.85f * (1.0f / 0.9375f);
		for (int j = 0; j < gh; j++) {
			float v = ((float)(j * step) - hh) * inv_tall + .5f;
			float by = v * 3.0f;
			unsigned hy0[4], hy1[4];
			float fy_tab[4];
			for (int o = 0; o < 4; o++) {
				int per = 5 << o;
				float y = by * (float)(1 << o);
				int yi = cos_ifloor(y);
				float fy = y - (float)yi;
				fy = fy * fy * (3.0f - 2.0f * fy);
				int y0 = yi % per; if (y0 < 0) y0 += per;
				int y1 = y0 + 1 == per ? 0 : y0 + 1;
				unsigned s_term = (fbm_seed + (unsigned)o * 17u) * 2246822519u;
				hy0[o] = (unsigned)y0 * 668265263u + s_term;
				hy1[o] = (unsigned)y1 * 668265263u + s_term;
				fy_tab[o] = fy;
			}
			const float *dr0 = NULL, *dr1 = NULL;
			float dfy = 0.0f;
			if (use_dens) {
				float dy = (v - (float)cos_ifloor(v)) * (float)cs->dh;
				int y0 = (int)dy; if (y0 >= cs->dh) y0 = 0;
				int y1 = y0 + 1 == cs->dh ? 0 : y0 + 1;
				dr0 = cs->dens + (size_t)y0 * cs->dw;
				dr1 = cs->dens + (size_t)y1 * cs->dw;
				dfy = dy - (float)y0;
			}
			float *frow = f + (size_t)j * gw;
			for (int i = 0; i < gw; i++) {
				float sum = 0.0f;
				float amp = 0.5f;
				for (int o = 0; o < 4; o++) {
					float fx = fx_tab[o][i];
					float a = cos_hash_pre(hx0[o][i], hy0[o]);
					float b = cos_hash_pre(hx1[o][i], hy0[o]);
					float cv = cos_hash_pre(hx0[o][i], hy1[o]);
					float dv = cos_hash_pre(hx1[o][i], hy1[o]);
					sum += amp * cos_lerp(cos_lerp(a, b, fx), cos_lerp(cv, dv, fx), fy_tab[o]);
					amp *= 0.5f;
				}
				float val = fbm_scale * sum - 0.22f;
				if (use_dens) {
					int x0 = dx0_tab[i], x1 = dx1_tab[i];
					float fx = dfx_tab[i];
					float d = cos_lerp(cos_lerp(dr0[x0], dr0[x1], fx), cos_lerp(dr1[x0], dr1[x1], fx), dfy);
					val += dens_weight * cos_clamp((d - cs->dmean) * dens_inv + 0.5f, 0.0f, 1.0f);
				}
				frow[i] = cos_clamp(val, 0.0f, 1.0f) * 255.0f;
			}
		}
	} else {
		for (int j = 0; j < gh; j++) {
			float v = ((float)(j * step) - hh) * inv_tall + .5f;
			for (int i = 0; i < gw; i++) {
				float u = ((float)(i * step) - hw) * inv_wide + .5f;
				f[j * gw + i] = cos_gas_w(cs, u, v, seed, dens_weight) * 255.0f;
			}
		}
	}
	int W = c->W, H = c->H;
	// Process scanline-by-scanline across each tile strip so destination writes stay 100% sequential in memory.
	for (int j = 0; j < gh - 1; j++) {
		int y0 = j * step, y1 = y0 + step;
		if (y0 >= H) break;
		if (y1 > H) y1 = H;
		const float *r0 = f + (size_t)j * gw, *r1 = r0 + gw;
		for (int y = y0; y < y1; y++) {
			float fy = (float)(y - y0) * (1.0f / (float)step);
			uint32_t *row = p + (size_t)y * W;
			int32_t left = (int32_t)((r0[0] + (r1[0] - r0[0]) * fy) * 65536.0f);
			if (left < 0) left = 0; else if (left > (255 << 16)) left = 255 << 16;
			for (int i = 0; i < gw - 1; i++) {
				int x0 = i * step, x1 = x0 + step;
				if (x0 >= W) break;
				if (x1 > W) x1 = W;
				int32_t right = (int32_t)((r0[i + 1] + (r1[i + 1] - r0[i + 1]) * fy) * 65536.0f);
				if (right < 0) right = 0; else if (right > (255 << 16)) right = 255 << 16;
				if (left < (26 << 16) && right < (26 << 16)) { left = right; continue; }
				int32_t g = left;
				int32_t dg = (right - left) / step;
#ifdef __SSE2__
				if (x1 - x0 == 12) {
					uint32_t *dst = row + x0;
					uint32_t l_col = gas_lut[(uint32_t)left >> 16];
					uint32_t r_col = gas_lut[(uint32_t)right >> 16];
					if (l_col == r_col) {
						if (l_col) {
							__m128i vc = _mm_set1_epi32((int)l_col);
							_mm_storeu_si128((__m128i *)(dst + 0), _mm_adds_epu8(_mm_loadu_si128((const __m128i *)(dst + 0)), vc));
							_mm_storeu_si128((__m128i *)(dst + 4), _mm_adds_epu8(_mm_loadu_si128((const __m128i *)(dst + 4)), vc));
							_mm_storeu_si128((__m128i *)(dst + 8), _mm_adds_epu8(_mm_loadu_si128((const __m128i *)(dst + 8)), vc));
						}
					} else {
						for (int blk = 0; blk < 12; blk += 4) {
							uint32_t a0 = gas_lut[(uint32_t)g >> 16]; g += dg;
							uint32_t a1 = gas_lut[(uint32_t)g >> 16]; g += dg;
							uint32_t a2 = gas_lut[(uint32_t)g >> 16]; g += dg;
							uint32_t a3 = gas_lut[(uint32_t)g >> 16]; g += dg;
							__m128i va = _mm_set_epi32((int)a3, (int)a2, (int)a1, (int)a0);
							_mm_storeu_si128((__m128i *)(dst + blk), _mm_adds_epu8(_mm_loadu_si128((const __m128i *)(dst + blk)), va));
						}
					}
					left = right;
					continue;
				}
#endif
				for (int x = x0; x < x1; x++) {
					row[x] = cos_sat_add_px(row[x], gas_lut[(uint32_t)g >> 16]);
					g += dg;
				}
				left = right;
			}
		}
	}
}
static void cos_stars(struct ca *c, uint32_t *p, double s) {
	const struct cosmos *cs = &c->cs;
	double wide = c->W * s, tall = c->W * .6 * s; if (wide < 8) return;
	cos_gas_draw(c, p, wide, tall, cs->seed, .3f, 0xFF243C8C, 0xFFB45AA0, .7f);
	double hw = c->W * 0.5, hh = c->H * 0.5, smin = fmax(.5, s);
	for (int i = 0; i < cs->nstars; i++) {
		const struct cosmos_star *st = &cs->stars[i];
		double age = cs->t - st->born;
		float flash = (float)(2.0 * exp(-age / 1.2)), rise = (float)fmin(1.0, age / .8);
		float inten = st->mag * (rise * .85f + flash);
		uint32_t col = cos_mix(0xFFFFD27A, 0xFFBFD8FF, st->mag);
		double rad = (2.0 + 4.0 * st->mag) * smin + flash * 5.0;
		double L = st->mag > .75f ? (6.0 + 14.0 * st->mag) * smin : 0.0;
		for (int ty = -1; ty <= 1; ty++) {
			double y = hh + (st->y + ty - .5) * tall;
			if (y < -40.0 || y > c->H + 40.0) continue;
			for (int tx = -1; tx <= 1; tx++) {
				double x = hw + (st->x + tx - .5) * wide;
				if (x < -40.0 || x > c->W + 40.0) continue;
				cos_glow(c, p, x, y, rad, col, inten);
				cos_add(c, p, (int)x, (int)y, 0xFFFFFFFF, inten);
				if (L > 0.0) {
					cos_line(c, p, x - L, y, x + L, y, col, inten * .5f);
					cos_line(c, p, x, y - L, x, y + L, col, inten * .5f);
				}
			}
		}
	}
}
// The galaxy's stars never change, only their angle: hashes, radii and pre-scaled colours are computed once.
#define COS_GALAXY_STARS 7000
static struct { float r, th, omega, c0, s0; uint32_t col_main, col_6, col_4; uint8_t halo; } cos_gal[COS_GALAXY_STARS];
static void cos_galaxy_init(void) {
	static bool ready; if (ready) return; ready = true;
	cos_luts_init();
	for (int i = 0; i < COS_GALAXY_STARS; i++) {
		float h1 = cos_hash(i, 1, 77), h2 = cos_hash(i, 2, 77), h3 = cos_hash(i, 3, 77);
		float bright; uint32_t col;
		if (i < 1300) {
			float r = powf(h1, 2.f) * .2f;
			cos_gal[i].r = r; cos_gal[i].th = h2 * 6.2832f; cos_gal[i].omega = .15f;
			cos_gal[i].c0 = cosf(cos_gal[i].th); cos_gal[i].s0 = sinf(cos_gal[i].th);
			bright = .6f; col = 0xFFFFDDAA;
		} else {
			float r = powf(h1, .7f);
			cos_gal[i].r = r; cos_gal[i].omega = .5f / (.15f + r) * .05f;
			cos_gal[i].th = (i & 1) * 3.14159f + r * 5.5f + (h2 - .5f) * .6f * (1.15f - r);
			bright = cos_clamp(.32f + (1 - r) * .5f + h3 * .35f, 0, 1);
			col = cos_mix(0xFFFFD6A0, 0xFFA8C4FF, cos_clamp(r * 1.2f, 0, 1));
		}
		unsigned ia = (unsigned)(bright * 256.0f); if (ia > 256u) ia = 256u;
		unsigned rr = (col >> 16) & 255u, gg = (col >> 8) & 255u, bb = col & 255u;
		cos_gal[i].col_main = (((rr * ia) >> 8) << 16) | (((gg * ia) >> 8) << 8) | ((bb * ia) >> 8);
		cos_gal[i].halo = bright > .6f ? 1 : 0;
		if (cos_gal[i].halo) {
			unsigned ia6 = (ia * 154u) >> 8, ia4 = (ia * 102u) >> 8;
			cos_gal[i].col_6 = (((rr * ia6) >> 8) << 16) | (((gg * ia6) >> 8) << 8) | ((bb * ia6) >> 8);
			cos_gal[i].col_4 = (((rr * ia4) >> 8) << 16) | (((gg * ia4) >> 8) << 8) | ((bb * ia4) >> 8);
		}
	}
}
static void cos_galaxy(struct ca *c, uint32_t *p, double s) {
	const struct cosmos *cs = &c->cs;
	float Rg = (float)(fmin(c->W, c->H) * .62 * s); if (Rg < 4.0f) return;
	float tilt = .5f, ct = cosf(tilt) * Rg, st = sinf(tilt) * Rg;
	float cty = ct * .46f, sty = st * .46f;
	float cx = (float)c->W * 0.5f, cy = (float)c->H * 0.5f, t = (float)cs->t;
	cos_galaxy_init();
	cos_glow(c, p, cx, cy, (double)Rg * .26, 0xFFFFD9A0, .6f);
	unsigned W = (unsigned)c->W, H = (unsigned)c->H;
	float bs, bc;
	sincosf(t * .15f, &bs, &bc);
	for (int i = 0; i < 1300; i++) {
		float r = cos_gal[i].r;
		float cn = cos_gal[i].c0 * bc - cos_gal[i].s0 * bs;
		float sn = cos_gal[i].s0 * bc + cos_gal[i].c0 * bs;
		float gx = r * cn, gy = r * sn;
		int ix = (int)(cx + gx * ct - gy * sty), iy = (int)(cy + gx * st + gy * cty);
		if ((unsigned)ix >= W || (unsigned)iy >= H) continue;
		size_t idx = (size_t)iy * W + (unsigned)ix;
		p[idx] = cos_sat_add_px(p[idx], cos_gal[i].col_main);
	}
	for (int i = 1300; i < COS_GALAXY_STARS; i++) {
		float r = cos_gal[i].r, sn, cn;
		cos_fast_sincos(cos_gal[i].th + t * cos_gal[i].omega, &sn, &cn);
		float gx = r * cn, gy = r * sn;
		int ix = (int)(cx + gx * ct - gy * sty), iy = (int)(cy + gx * st + gy * cty);
		if ((unsigned)ix >= W || (unsigned)iy >= H) continue;
		size_t idx = (size_t)iy * W + (unsigned)ix;
		p[idx] = cos_sat_add_px(p[idx], cos_gal[i].col_main);
		if (cos_gal[i].halo) {
			uint32_t c6 = cos_gal[i].col_6;
			if ((unsigned)(ix + 1) < W) p[idx + 1] = cos_sat_add_px(p[idx + 1], c6);
			if ((unsigned)(iy + 1) < H) {
				p[idx + W] = cos_sat_add_px(p[idx + W], c6);
				if ((unsigned)(ix + 1) < W)
					p[idx + W + 1] = cos_sat_add_px(p[idx + W + 1], cos_gal[i].col_4);
			}
		}
	}
}
static void cos_universe(struct ca *c, uint32_t *p, double s) {
	const struct cosmos *cs = &c->cs; if (!cs->wx || !cs->wdist) return;
	double a = 1 + .014 * cs->uni_t, R = fmin(c->W, c->H) * .5 * s * a, cx = c->W / 2.0, cy = c->H / 2.0, ax = c->W / (double)c->H;
	cos_gas_draw(c, p, c->W * a * s * 1.6, c->W * .6 * a * s * 1.6, cs->seed ^ 0xC0FFEEu, 0.f, 0xFF3A1018, 0xFFB04050, .85f); // relic glow: warm and smooth
	double Rx = R * ax;
	for (int e = 0; e < cs->nedges; e++)
		cos_line(c, p, cx + cs->nodex[cs->edge_a[e]] * Rx, cy + cs->nodey[cs->edge_a[e]] * R, cx + cs->nodex[cs->edge_b[e]] * Rx, cy + cs->nodey[cs->edge_b[e]] * R, 0xFF7C96C8, .26f);
	float zscale = (float)(a * .55);
	unsigned W = (unsigned)c->W, H = (unsigned)c->H;
	for (int g = 0; g < COS_WEB_GALAXIES; g++) {
		double x = cx + cs->wx[g] * Rx, y = cy + cs->wy[g] * R;
		int ix = (int)x, iy = (int)y;
		if ((unsigned)ix >= W || (unsigned)iy >= H) continue;
		float z = cs->wdist[g] * zscale; if (z > 1.0f) z = 1.0f;
		uint32_t col = cos_mix_i(0xFFD8E6FF, 0xFFFF7A45, (int)(z * 256.0f));
		float b = cs->wb[g] * (1.0f - z * .25f) * 1.3f;
		float b1 = b > 1.0f ? 1.0f : b, b6 = b * .6f > 1.0f ? 1.0f : b * .6f;
		unsigned ia1 = (unsigned)(b1 * 256.0f), ia6 = (unsigned)(b6 * 256.0f);
		unsigned rr = (col >> 16) & 255u, gg = (col >> 8) & 255u, bb = col & 255u;
		size_t idx = (size_t)iy * W + (unsigned)ix;
		p[idx] = cos_sat_add_rgb(p[idx], (rr * ia1) >> 8, (gg * ia1) >> 8, (bb * ia1) >> 8);
		unsigned r6 = (rr * ia6) >> 8, g6 = (gg * ia6) >> 8, b6c = (bb * ia6) >> 8;
		if ((unsigned)(ix + 1) < W) p[idx + 1] = cos_sat_add_rgb(p[idx + 1], r6, g6, b6c);
		if ((unsigned)(iy + 1) < H) p[idx + W] = cos_sat_add_rgb(p[idx + W], r6, g6, b6c);
		if (cs->wb[g] > .7f) cos_glow(c, p, x, y, 3.5, col, .55f);
	}
}

static void cosmos_layer_to_frame_span(uint32_t *restrict frame, const uint32_t *restrict layer, size_t n, uint32_t w256) {
	size_t i = 0;
#ifdef __SSE2__
	__m128i zero = _mm_setzero_si128();
	if (w256 >= 255u) {
		for (; i + 4 <= n; i += 4) {
			__m128i vl = _mm_loadu_si128((const __m128i *)(layer + i));
			if (_mm_movemask_epi8(_mm_cmpeq_epi32(vl, zero)) == 0xFFFF) continue;
			__m128i vf = _mm_loadu_si128((const __m128i *)(frame + i));
			_mm_storeu_si128((__m128i *)(frame + i), _mm_adds_epu8(vf, vl));
		}
		for (; i < n; i++) if (layer[i]) frame[i] = cos_sat_add_px(frame[i], layer[i]);
		return;
	}
	__m128i vw = _mm_set1_epi16((short)w256);
	__m128i vmask = _mm_set1_epi32(0x00FFFFFF);
	for (; i + 4 <= n; i += 4) {
		__m128i vl = _mm_loadu_si128((const __m128i *)(layer + i));
		if (_mm_movemask_epi8(_mm_cmpeq_epi32(vl, zero)) == 0xFFFF) continue;
		__m128i lo = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(vl, zero), vw), 8);
		__m128i hi = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(vl, zero), vw), 8);
		__m128i vs = _mm_and_si128(_mm_packus_epi16(lo, hi), vmask);
		__m128i vf = _mm_loadu_si128((const __m128i *)(frame + i));
		_mm_storeu_si128((__m128i *)(frame + i), _mm_adds_epu8(vf, vs));
	}
	for (; i < n; i++) if (layer[i]) frame[i] = cos_sat_add_px(frame[i], cos_scale_px_256(layer[i], w256));
#else
	if (w256 >= 255u) {
		for (; i + 3 < n; i += 4) {
			uint32_t l0 = layer[i], l1 = layer[i + 1], l2 = layer[i + 2], l3 = layer[i + 3];
			if ((l0 | l1 | l2 | l3) == 0) continue;
			if (l0) frame[i]     = cos_sat_add_px(frame[i], l0);
			if (l1) frame[i + 1] = cos_sat_add_px(frame[i + 1], l1);
			if (l2) frame[i + 2] = cos_sat_add_px(frame[i + 2], l2);
			if (l3) frame[i + 3] = cos_sat_add_px(frame[i + 3], l3);
		}
		for (; i < n; i++) if (layer[i]) frame[i] = cos_sat_add_px(frame[i], layer[i]);
		return;
	}
	for (; i + 3 < n; i += 4) {
		uint32_t l0 = layer[i], l1 = layer[i + 1], l2 = layer[i + 2], l3 = layer[i + 3];
		if ((l0 | l1 | l2 | l3) == 0) continue;
		if (l0) frame[i]     = cos_sat_add_px(frame[i], cos_scale_px_256(l0, w256));
		if (l1) frame[i + 1] = cos_sat_add_px(frame[i + 1], cos_scale_px_256(l1, w256));
		if (l2) frame[i + 2] = cos_sat_add_px(frame[i + 2], cos_scale_px_256(l2, w256));
		if (l3) frame[i + 3] = cos_sat_add_px(frame[i + 3], cos_scale_px_256(l3, w256));
	}
	for (; i < n; i++) if (layer[i]) frame[i] = cos_sat_add_px(frame[i], cos_scale_px_256(layer[i], w256));
#endif
}
static void cosmos_layer_to_frame(struct ca *c, uint32_t *restrict frame, const uint32_t *restrict layer, double weight) {
	uint32_t w256 = (uint32_t)(weight * 256.0); if (!w256) return;
	cosmos_layer_to_frame_span(frame, layer, (size_t)c->W * c->H, w256);
}
static void render_cosmos(struct ca *c, uint32_t *frame) {
	struct cosmos *cs = &c->cs;
	size_t need = (size_t)c->W * c->H;
	typedef void (*phase_fn)(struct ca *, uint32_t *, double);
	static const phase_fn fns[COS_PHASES] = { cos_cells, cos_geometry, cos_land, cos_planet, cos_stars, cos_galaxy, cos_universe };
	// Phases 4..6 are purely additive: at full weight during dwell they draw directly onto frame without the scratch buffer.
	static const bool pure_additive[COS_PHASES] = { false, false, false, false, true, true, true };
	for (int k = 0; k < COS_PHASES; k++) {
		double s, w; cos_view(cs->zoom, k, &s, &w);
		if (w <= 0.003) continue;
		if (pure_additive[k] && w >= 0.996) {
			fns[k](c, frame, s);
			continue;
		}
		if (cs->layer_n != need) { free(cs->layer); cs->layer = malloc(need * 4); cs->layer_n = cs->layer ? need : 0; }
		if (!cs->layer) return;
		if (k == 3) {
			// Planet only touches pixels inside its atmosphere disc: clear and composite only that bounding box.
			int R = (int)(fmin(c->W, c->H) * .27 * s);
			if (R < 2) continue;
			int cx = c->W / 2, cy = c->H / 2, lim = (int)(R * 1.2f) + 3;
			int x0 = cx - lim; if (x0 < 0) x0 = 0;
			int x1 = cx + lim; if (x1 >= c->W) x1 = c->W - 1;
			int y0 = cy - lim; if (y0 < 0) y0 = 0;
			int y1 = cy + lim; if (y1 >= c->H) y1 = c->H - 1;
			size_t span = (size_t)(x1 - x0 + 1);
			for (int y = y0; y <= y1; y++)
				memset(cs->layer + (size_t)y * c->W + x0, 0, span * 4);
			cos_planet(c, cs->layer, s);
			uint32_t w256 = (uint32_t)(w * 256.0);
			if (w256) {
				for (int y = y0; y <= y1; y++)
					cosmos_layer_to_frame_span(frame + (size_t)y * c->W + x0, cs->layer + (size_t)y * c->W + x0, span, w256);
			}
			continue;
		}
		memset(cs->layer, 0, need * 4);
		fns[k](c, cs->layer, s);
		cosmos_layer_to_frame(c, frame, cs->layer, w);
	}
}

static bool cosmos_set(struct ca *c, bool on) {
	if (on == c->cs.on) return true;
	c->cs.on = on;
	if (on) {
		c->edit = false; c->manual = false; update_input(c);
		if (c->volume) { c->volume = false; c->slice = -1; if (!sim_alloc(c)) { c->running = false; return false; } reseed(c); }
		if (c->cs.speed <= 0) c->cs.speed = 1;
		c->cs.auto_zoom = true; c->cs.dir = 1; c->cs.dwell = COS_DWELL_S;
		c->cs.seed = c->base_seed ? c->base_seed : c->seed | 1; // fixed for the session: rule changes keep the landscape
	}
	if (!apply_geometry(c)) return false; // the cosmos draws at buffer scale 1
	if (on) { cosmos_observe(c); cosmos_rebuild(c); }
	return true;
}
static int cosmos_phase_index(const char *name) {
	for (int k = 0; k < COS_PHASES; k++) if (!strcmp(name, COS_NAMES[k])) return k;
	char *end; long v = strtol(name, &end, 10);
	return (*name && !*end && v >= 0 && v < COS_PHASES) ? (int)v : -1;
}
static bool cosmos_control(struct ca *c, const char *verb, const char *arg) {
	struct cosmos *cs = &c->cs;
	if (!strcmp(verb, "cosmos")) {
		if (!*arg || !strcmp(arg, "toggle")) return cosmos_set(c, !cs->on);
		if (!strcmp(arg, "on")) return cosmos_set(c, true);
		if (!strcmp(arg, "off")) return cosmos_set(c, false);
		return false;
	}
	if (!cs->on) return false;
	if (!strcmp(verb, "phase")) { int k = cosmos_phase_index(arg); if (k < 0) return false; cosmos_goto(cs, k); return true; }
	if (!strcmp(verb, "zoom")) {
		if (!strcmp(arg, "auto")) { cs->auto_zoom = true; cs->dwell = 0; cs->dir = cs->zoom >= COS_PHASES - 1 ? -1 : 1; return true; }
		if (!strcmp(arg, "hold")) { cs->auto_zoom = false; cs->target = (int)lround(cs->zoom); cs->zoom = cs->target; return true; }
		char *end; double z = strtod(arg, &end); if (!*arg || *end || !isfinite(z) || z < 0 || z > COS_PHASES - 1) return false;
		cs->auto_zoom = false; cs->zoom = z; cs->target = (int)lround(z); return true;
	}
	if (!strcmp(verb, "speed")) { char *end; double v = strtod(arg, &end); if (!*arg || *end || !isfinite(v) || v < .1 || v > 8) return false; cs->speed = v; return true; }
	return false;
}
static void cosmos_config(struct ca *c) {
	const char *env = getenv("CUBE_CA_COSMOS"); bool want = false;
	char user[512]; const char *home = getenv("HOME"); const char *paths[2] = { "/etc/whitecube/config", NULL };
	if (home && snprintf(user, sizeof(user), "%s/.config/whitecube/config", home) < (int)sizeof(user)) paths[1] = user;
	for (int i = 0; i < 2; i++) {
		if (!paths[i]) continue;
		FILE *f = fopen(paths[i], "r"); char line[128]; if (!f) continue;
		while (fgets(line, sizeof(line), f)) {
			if (!strchr(line, '\n')) { int ch; while ((ch = fgetc(f)) != EOF && ch != '\n') {} }
			if (!strncmp(line, "cosmos=", 7)) want = line[7] == '1';
		}
		fclose(f);
	}
	if (env && *env) want = *env == '1'; // the environment wins over both config files
	c->cs.speed = 1; c->cs.want_on = want;
}
