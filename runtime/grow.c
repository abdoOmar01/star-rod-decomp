/* Continue a fixed picture (title, menus, sub-games) beyond its left and right
 * edge: the same idea as tools/scenery.py, but while the game runs. The picture
 * itself tells which tiles stand beside and on top of each other; each new
 * column is the one that fits best to the two before it. */
#include <string.h>
#include "wide.h"

#define ROWS 30
#define COLS 32
#define IDS 1024                /* tile | palette << 8 */
#define CHOICES 24

static uint8_t beside[IDS][IDS], above[IDS][IDS];

static void learn(const uint16_t g[ROWS][COLS], int n) {
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < COLS; x++) {
            if (x) beside[g[y][x - 1]][g[y][x]] = n ? beside[g[y][x - 1]][g[y][x]] + (beside[g[y][x - 1]][g[y][x]] < 255) : 0;
            if (y) above[g[y - 1][x]][g[y][x]] = n ? above[g[y - 1][x]][g[y][x]] + (above[g[y - 1][x]][g[y][x]] < 255) : 0;
        }
}

/* fewer pairs seen = dearer; about -log(n / (n + 4)) */
static float price(int n) {
    static const float p[] = {9, 1.61f, 1.1f, .85f, .69f, .59f, .51f, .45f, .41f};
    return n < 9 ? p[n] : 4.0f / n;
}

/* the tile seen most often in the rows around y */
static uint16_t most_common(const uint16_t g[ROWS][COLS], int y) {
    static uint8_t count[IDS];
    uint16_t best = g[y][0];
    int from = y < 2 ? 0 : y - 2, to = y > ROWS - 3 ? ROWS - 1 : y + 2;
    for (int v = from; v <= to; v++) for (int x = 0; x < COLS; x++) if (++count[g[v][x]] > count[best]) best = g[v][x];
    for (int v = from; v <= to; v++) for (int x = 0; x < COLS; x++) count[g[v][x]] = 0;
    return best;
}

static void grow_side(const uint16_t g[ROWS][COLS], int right, uint16_t out[ROWS][GROWN]) {
    uint16_t near[ROWS], far[ROWS], common[ROWS];
    for (int y = 0; y < ROWS; y++) {
        near[y] = g[y][right ? COLS - 1 : 0];
        far[y] = g[y][right ? COLS - 2 : 1];
        common[y] = most_common(g, y);
    }
    int step = right ? 1 : -1;
    for (int n = 0; n < GROWN; n++) {
        uint16_t id[ROWS][CHOICES];
        uint8_t from[ROWS][CHOICES];
        float cost[ROWS][CHOICES];
        int choices[ROWS];
        for (int y = 0; y < ROWS; y++) {
            int k = 0, twice[CHOICES] = {0};
            for (int v = 0; v < ROWS; v++)
                for (int x = 0; x < COLS; x++) {
                    if (g[v][x] != near[y] || x + step < 0 || x + step >= COLS) continue;
                    uint16_t b = g[v][x + step];
                    int i = 0;
                    while (i < k && id[y][i] != b) i++;
                    if (i == k) { if (k == CHOICES) continue; id[y][k++] = b; }
                    if (x - step >= 0 && x - step < COLS && g[v][x - step] == far[y]) twice[i] += 1 + (v == y);
                }
            if (!k) {
                id[y][k] = near[y];
                twice[k++] = 0;
                if (common[y] != near[y]) { id[y][k] = common[y]; twice[k++] = 0; }
            }
            choices[y] = k;
            for (int i = 0; i < k; i++) {
                int once = right ? beside[near[y]][id[y][i]] : beside[id[y][i]][near[y]];
                float c = twice[i] ? 1.5f * price(twice[i]) : 3 + price(once), best = 0;
                from[y][i] = 0;
                if (y) {
                    best = 1e9f;
                    for (int j = 0; j < choices[y - 1]; j++) {
                        int seen = above[id[y - 1][j]][id[y][i]];
                        float t = cost[y - 1][j] + (seen ? 2.0f / (seen + 1) : 10);
                        if (t < best) { best = t; from[y][i] = j; }
                    }
                }
                cost[y][i] = best + c;
            }
        }
        int i = 0;
        for (int k = 1; k < choices[ROWS - 1]; k++) if (cost[ROWS - 1][k] < cost[ROWS - 1][i]) i = k;
        for (int y = ROWS - 1; y >= 0; y--) {
            out[y][n] = id[y][i];
            i = from[y][i];
        }
        for (int y = 0; y < ROWS; y++) { far[y] = near[y]; near[y] = out[y][n]; }
    }
}

/* ---- Scattered decoration: stars, eggs, bubbles on an empty ground ----
 * The best fit would soon be nothing at all. So here the tiles are drawn at random,
 * as often as in the picture and only next to tiles they have there. */
#define KINDS 96
#define TRIES 24
#define BANDS 3
#define NEAR_EDGE 2             /* columns that show what the decoration is */
#define LARGEST 7               /* tiles; larger things (signs, text, Kirby) appear only once */

static int blank_of(const uint16_t g[ROWS][COLS]) {
    static uint16_t count[IDS];
    memset(count, 0, sizeof count);
    int best = g[0][0];
    for (int y = 0; y < ROWS; y++)
        for (int i = 0; i < 2 * NEAR_EDGE; i++) {
            int t = g[y][i < NEAR_EDGE ? i : COLS - 1 - i + NEAR_EDGE];
            if (++count[t] > count[best]) best = t;
        }
    return best;
}

/* Is there empty ground everywhere along both edges, with things strewn over it?
 * What repeats evenly from top to bottom is a border instead. */
static int scattered(const uint16_t g[ROWS][COLS], int blank) {
    int things = 0, run = 0;
    for (int y = 0; y < ROWS; y++) {
        int empty = 0;
        for (int i = 0; i < NEAR_EDGE; i++) empty += (g[y][i] == blank) + (g[y][COLS - 1 - i] == blank);
        things += 2 * NEAR_EDGE - empty;
        run = empty ? 0 : run + 1;
        if (run > 3) return 0;
    }
    if (things < 6) return 0;
    for (int p = 1; p <= 8; p++) {
        int same = 0;
        for (int y = 0; y + p < ROWS; y++)
            for (int x = 0; x < 3; x++) same += (g[y][x] == g[y + p][x]) + (g[y][COLS - 1 - x] == g[y + p][COLS - 1 - x]);
        if (same * 100 >= (ROWS - p) * 6 * 95) return 0;
    }
    return 1;
}

/* A pattern that repeats exactly all around the picture simply goes on. */
static int repeated(const uint16_t g[ROWS][COLS], int right, uint16_t out[ROWS][GROWN]) {
    for (int py = 1; py <= 10; py++)
        for (int px = 1; px <= 10; px++) {
            int tile[10][10], wrong = 0;
            memset(tile, -1, sizeof tile);
            for (int y = 0; y < ROWS; y++)
                for (int x = 0; x < COLS; x++) {
                    if (x >= NEAR_EDGE && x < COLS - NEAR_EDGE && y > 2 && y < ROWS - 3) continue;
                    int *t = &tile[y % py][x % px];
                    if (*t < 0) *t = g[y][x];
                    else wrong += *t != g[y][x];
                }
            if (wrong) continue;
            for (int y = 0; y < ROWS; y++)
                for (int n = 0; n < GROWN; n++) {
                    int x = right ? COLS + n : -1 - n;
                    out[y][n] = tile[y % py][(x % px + px) % px];
                }
            return 1;
        }
    return 0;
}

/* Everything connected with the tile at x, y; returns whether it is small. */
static int whole_thing(const uint16_t g[ROWS][COLS], int blank, int x, int y, uint8_t part[ROWS][COLS]) {
    int16_t todo[ROWS * COLS];
    int n = 0, x0 = x, x1 = x, y0 = y, y1 = y;
    memset(part, 0, ROWS * COLS);
    part[y][x] = 1;
    todo[n++] = y * COLS + x;
    while (n) {
        int at = todo[--n], cx = at % COLS, cy = at / COLS;
        if (cx < x0) x0 = cx;
        if (cx > x1) x1 = cx;
        if (cy < y0) y0 = cy;
        if (cy > y1) y1 = cy;
        static const int8_t dx[] = {1, -1, 0, 0}, dy[] = {0, 0, 1, -1};
        for (int d = 0; d < 4; d++) {
            int u = cx + dx[d], v = cy + dy[d];
            if (u < 0 || u >= COLS || v < 0 || v >= ROWS || part[v][u] || g[v][u] == blank) continue;
            part[v][u] = 1;
            todo[n++] = v * COLS + u;
        }
    }
    return x1 - x0 < LARGEST && y1 - y0 < LARGEST;
}

static uint32_t dice;
static float roll(void) {
    dice = dice * 1664525 + 1013904223;
    return (dice >> 8) / 16777216.0f;
}

/* Separate things, such as stars: whole ones are copied to free places, always two at
 * the same distance from the middle. Returns 0 if the decoration is not made of such things. */
#define THINGS 48
#define MARGIN 4                /* columns that show how crowded it is */
typedef struct { int w, h, count, cut; uint16_t t[LARGEST][LARGEST]; } thing_t;

static int holds(const thing_t *b, const thing_t *a, int blank) {
    if (a->w * a->h >= b->w * b->h) return 0;
    for (int c = 0; c + a->w <= b->w; c++)
        for (int r = 0; r + a->h <= b->h; r++) {
            int same = 1;
            for (int v = 0; v < a->h; v++) for (int u = 0; u < a->w; u++) same &= a->t[v][u] == blank || a->t[v][u] == b->t[r + v][c + u];
            if (same) return 1;
        }
    return 0;
}

/* what the edge of the picture cuts goes on */
static void complete(const uint16_t g[ROWS][COLS], int right, int blank, const thing_t *things, int n, uint16_t out[ROWS][GROWN]) {
    for (int y = 0; y < ROWS; y++) for (int x = 0; x < GROWN; x++) out[y][x] = blank;
    for (int y = 0; y < ROWS; y++) {
        const thing_t *best = NULL;
        int most = 0, from = 0;
        for (int k = 0; k < n; k++)
            for (int c = 0; c < things[k].w - 1; c++) {
                const thing_t *t = &things[k];
                int u = right ? c : t->w - 1 - c, same = 0;
                for (int v = 0; v < t->h && y + v < ROWS && same >= 0; v++) {
                    if (t->t[v][u] == blank) continue;
                    same = t->t[v][u] == g[y + v][right ? COLS - 1 : 0] ? same + 1 : -1;
                }
                if (same > most) { most = same; best = t; from = c + 1; }
            }
        for (int v = 0; best && v < best->h && y + v < ROWS; v++)
            for (int c = from; c < best->w; c++) {
                int t = best->t[v][right ? c : best->w - 1 - c];
                if (t != blank && out[y + v][c - from] == blank) out[y + v][c - from] = t;
            }
    }
}

/* Can it stand x columns beside the picture, touching nothing? With `put`: put it there. */
static int stand(const uint16_t g[ROWS][COLS], int right, int blank, const thing_t *t, int x, int y, int put, uint16_t out[ROWS][GROWN]) {
    for (int v = 0; v < t->h; v++)
        for (int u = 0; u < t->w; u++) {
            int ty = y + v, n = right ? x + u : x + t->w - 1 - u;
            if (t->t[v][u] == blank || ty < 0 || ty >= ROWS) continue;
            if (put) {
                if (n < GROWN) out[ty][n] = t->t[v][u];
                continue;
            }
            static const int8_t dx[] = {0, 1, -1, 0, 0}, dy[] = {0, 0, 0, 1, -1};
            for (int d = 0; d < 5; d++) {
                int c = n + dx[d], r = ty + dy[d];
                if (r < 0 || r >= ROWS || c >= GROWN) continue;
                if ((c >= 0 ? out[r][c] : g[r][right ? COLS - 1 : 0]) != blank) return 0;
            }
        }
    return 1;
}

static int place_things(const uint16_t g[ROWS][COLS], int blank, uint16_t left[ROWS][GROWN], uint16_t right[ROWS][GROWN]) {
    static thing_t things[THINGS];
    static uint8_t part[ROWS][COLS], done[ROWS][COLS], large[ROWS][COLS];
    int n = 0, total = 0, known = 0, cells = 0, used[ROWS] = {0};
    float wanted[BANDS] = {0}, room[BANDS] = {0}, filled[BANDS] = {0};
    memset(done, 0, sizeof done);
    memset(large, 0, sizeof large);
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < COLS; x++) {
            if (done[y][x] || g[y][x] == blank) continue;
            int small = whole_thing(g, blank, x, y, part), x0 = COLS, x1 = 0, y0 = ROWS, y1 = 0;
            for (int v = 0; v < ROWS; v++)
                for (int u = 0; u < COLS; u++)
                    if (part[v][u]) {
                        done[v][u] = 1;
                        large[v][u] = !small;
                        if (small) used[v] = 1;
                        if (u < x0) x0 = u;
                        if (u > x1) x1 = u;
                        if (v < y0) y0 = v;
                        if (v > y1) y1 = v;
                    }
            if (!small || !y0 || y1 == ROWS - 1) continue;
            if (x0 >= MARGIN + 2 && x1 < COLS - MARGIN - 2) continue;   /* perhaps a part of the picture itself */
            thing_t new = {.w = x1 - x0 + 1, .h = y1 - y0 + 1, .cut = !x0 || x1 == COLS - 1};
            if (new.h == 1 && new.w > 2) continue;                      /* text */
            for (int v = 0; v < LARGEST; v++)
                for (int u = 0; u < LARGEST; u++) new.t[v][u] = v < new.h && u < new.w && part[y0 + v][x0 + u] ? g[y0 + v][x0 + u] : blank;
            int i = 0;
            while (i < n && memcmp(things[i].t, new.t, sizeof new.t)) i++;
            if (i < n) things[i].cut &= new.cut;
            else if (n < THINGS) things[n++] = new;
        }
    /* not what the edge cuts from another thing, nor two things that touch */
    for (int i = 0; i < n; i++)
        for (int k = 0; k < n; k++) {
            if (i == k || !(things[i].cut ? holds(&things[k], &things[i], blank) : !things[k].cut && holds(&things[i], &things[k], blank))) continue;
            things[i--] = things[--n];
            break;
        }
    for (int k = 0; k < n; k++) {               /* how often is it there, also where it touches others? */
        const thing_t *t = &things[k];
        for (int y = 0; y + t->h <= ROWS; y++)
            for (int x = 0; x + t->w <= COLS; x++) {
                int same = 1;
                for (int v = 0; v < t->h; v++) for (int u = 0; u < t->w; u++) same &= t->t[v][u] == blank || t->t[v][u] == g[y + v][x + u];
                things[k].count += same;
            }
    }
    int first = 0, last = ROWS - 1;
    while (first < last && !used[first]) first++;
    while (last > first && !used[last]) last--;
    /* do they explain what stands at the edges? */
    for (int y = 0; y < ROWS; y++)
        for (int i = 0; i < 2 * MARGIN; i++) {
            int x = i < MARGIN ? i : COLS - 1 - i + MARGIN, band = y * BANDS / ROWS;
            if (large[y][x] && x >= NEAR_EDGE && x < COLS - NEAR_EDGE) continue;
            room[band]++;
            if (g[y][x] == blank) continue;
            wanted[band]++;
            cells++;
            int found = 0;
            for (int k = 0; k < n && !found; k++)
                for (int c = 0; c < LARGEST * LARGEST; c++) found |= things[k].t[c / LARGEST][c % LARGEST] == g[y][x];
            known += found;
        }
    for (int k = 0; k < n; k++) total += things[k].count;
    if (total < 4 || known * 10 < cells * 9) return 0;
    for (int i = 0; i < BANDS; i++) wanted[i] = room[i] ? wanted[i] / room[i] * GROWN * ROWS / BANDS : 0;

    complete(g, 0, blank, things, n, left);
    complete(g, 1, blank, things, n, right);
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < GROWN; x++) filled[y * BANDS / ROWS] += ((left[y][x] != blank) + (right[y][x] != blank)) * .5f;
    /* New ones, the largest first, each as far from its like (also in the picture) as a few random places allow. */
    int order[THINGS], area[THINGS] = {0}, all = 0;
    float cells_wanted = 0;
    for (int k = 0; k < n; k++) {
        for (int c = 0; c < LARGEST * LARGEST; c++) area[k] += things[k].t[c / LARGEST][c % LARGEST] != blank;
        all += area[k] * things[k].count;
        int i = k;
        for (; i && area[order[i - 1]] < area[k]; i--) order[i] = order[i - 1];
        order[i] = k;
    }
    for (int i = 0; i < BANDS; i++) cells_wanted += wanted[i];
    dice = 6;
    for (int o = 0; o < n; o++) {
        const thing_t *t = &things[order[o]];
        struct { float x, y; } at[128];
        int placed = 0, more = t->count * cells_wanted / all + .5f;
        for (int y = 0; y + t->h <= ROWS; y++)
            for (int x = 0; x + t->w <= COLS; x++) {
                int same = 1;
                for (int v = 0; v < t->h; v++) for (int u = 0; u < t->w; u++) same &= t->t[v][u] == blank || t->t[v][u] == g[y + v][x + u];
                if (!same || placed + 2 > 64) continue;
                at[placed].x = -x - t->w * .5f;             /* seen from the left edge, outwards */
                at[placed++].y = y + t->h * .5f;
                at[placed].x = x + t->w * .5f - COLS;       /* and from the right one */
                at[placed++].y = y + t->h * .5f;
            }
        for (int turn = 0; turn < 4 * more && more && placed < 128; turn++) {
            int bx = 0, by = 0;
            float far = -1;
            for (int i = 0; i < 40; i++) {
                int x = roll() * GROWN, y = (int)(roll() * (ROWS + t->h - 1)) - t->h + 1, ok = 1;
                for (int v = 0; v < t->h && ok; v++) {
                    int ty = y + v;
                    if (ty >= 0 && ty < ROWS) ok = ty >= first && ty <= last && filled[ty * BANDS / ROWS] < wanted[ty * BANDS / ROWS];
                }
                if (!ok || !stand(g, 0, blank, t, x, y, 0, left) || !stand(g, 1, blank, t, x, y, 0, right)) continue;
                float near = 1e9f, mx = x + t->w * .5f, my = y + t->h * .5f;
                for (int j = 0; j < placed; j++) {
                    float d = (at[j].x - mx) * (at[j].x - mx) + (at[j].y - my) * (at[j].y - my);
                    if (d < near) near = d;
                }
                if (near > far) { far = near; bx = x; by = y; }
            }
            if (far < 0) continue;
            more--;
            at[placed].x = bx + t->w * .5f;
            at[placed++].y = by + t->h * .5f;
            stand(g, 0, blank, t, bx, by, 1, left);
            stand(g, 1, blank, t, bx, by, 1, right);
            for (int v = 0; v < t->h; v++)
                for (int u = 0; u < t->w; u++)
                    if (t->t[v][u] != blank && by + v >= 0 && by + v < ROWS && bx + u < GROWN) filled[(by + v) * BANDS / ROWS]++;
        }
    }
    return 1;
}

static int is_text(uint8_t part[ROWS][COLS]) {
    int rows = 0, most = 0;
    for (int y = 0; y < ROWS; y++) {
        int n = 0;
        for (int x = 0; x < COLS; x++) n += part[y][x];
        rows += n > 0;
        if (n > most) most = n;
    }
    return rows == 1 && most > 2;
}

static void scatter_side(const uint16_t g[ROWS][COLS], int right, int blank, uint16_t best[ROWS][GROWN]) {
    static int16_t kind[IDS];
    static uint16_t pair[KINDS][KINDS], down[KINDS][KINDS];
    static uint8_t three[KINDS][KINDS][KINDS], part[ROWS][COLS];
    static float under[KINDS][KINDS];       /* chance of a kind below another */
    uint16_t out[ROWS][GROWN];
    float least = 1e9f, wanted[BANDS] = {0};
    uint16_t id[KINDS] = {blank}, count[KINDS] = {0}, below[KINDS] = {0};
    int16_t k[ROWS][COLS];
    int kinds = 1, total = 0, step = right ? 1 : -1;
    memset(kind, -1, sizeof kind);
    memset(pair, 0, sizeof pair);
    memset(down, 0, sizeof down);
    memset(three, 0, sizeof three);
    kind[blank] = 0;
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < COLS; x++) {
            if (x >= NEAR_EDGE && x < COLS - NEAR_EDGE) continue;
            if (g[y][x] == blank) continue;
            int small = whole_thing(g, blank, x, y, part), often = 0;
            for (int v = 0; v < ROWS; v++) for (int u = 0; u < COLS; u++) often += g[v][u] == g[y][x];
            if (small ? is_text(part) : often < 3) continue;          /* the tip of something large */
            for (int v = 0; v < ROWS; v++)
                for (int u = 0; u < COLS; u++)
                    if ((small ? part[v][u] : u == x && v == y) && kind[g[v][u]] < 0 && kinds < KINDS) {
                        id[kinds] = g[v][u];
                        kind[g[v][u]] = kinds++;
                    }
        }
    for (int y = 0; y < ROWS; y++) for (int x = 0; x < COLS; x++) k[y][x] = kind[g[y][x]];
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < COLS; x++) {
            int c = k[y][x], b = x + step >= 0 && x + step < COLS ? k[y][x + step] : -1;
            if (c < 0) continue;
            count[c]++;
            total++;
            if (y + 1 < ROWS && k[y + 1][x] >= 0) { down[c][k[y + 1][x]]++; below[c]++; }
            if (b < 0) continue;
            pair[c][b]++;
            if (x - step >= 0 && x - step < COLS && k[y][x - step] >= 0) three[k[y][x - step]][c][b]++;
        }
    for (int a = 0; a < kinds; a++)
        for (int b = 0; b < kinds; b++) under[a][b] = (below[a] ? down[a][b] / (float)below[a] : !b) + 1e-6f;
    /* Two things that both can stand beside empty ground can stand beside each other,
     * even if they never do in the picture. */
    static float after[KINDS][KINDS];
    for (int a = 0; a < kinds; a++) {
        int seen = 0, seen0 = 0;
        for (int b = 0; b < kinds; b++) { seen += pair[a][b]; seen0 += pair[0][b]; }
        for (int b = 0; b < kinds; b++) after[a][b] = seen ? .1f * pair[a][0] / seen * pair[0][b] / (seen0 + 1) : 0;
    }
    for (int a = 1; a < kinds; a++)
        for (int b = 1; b < kinds; b++) if (below[a]) under[a][b] += .1f * down[a][0] / below[a] * down[0][b] / (below[0] + 1);
    for (int y = 0; y < ROWS; y++)
        for (int i = 0; i < NEAR_EDGE; i++)
            wanted[y * BANDS / ROWS] += ((g[y][i] != blank) + (g[y][COLS - 1 - i] != blank)) / (float)(2 * NEAR_EDGE);
    int tries = kinds > 24 ? TRIES / 8 : TRIES;     /* many kinds: a picture still being built */
    for (int try = 0; try < tries; try++) {
        int near[ROWS], far[ROWS];
        for (int y = 0; y < ROWS; y++) {
            near[y] = k[y][right ? COLS - 1 : 0];
            far[y] = k[y][right ? COLS - 2 : 1];
        }
        dice = 7 + right + 2 * try;
        roll();
        for (int n = 0; n < GROWN; n++) {
            /* the chance of each kind in each row, given all rows above it; then drawn from the bottom up */
            static float chance[ROWS][KINDS];
            for (int y = 0; y < ROWS; y++) {
                int seen1 = 0, seen2 = 0;
                for (int b = 0; b < kinds && near[y] >= 0; b++) {
                    seen1 += pair[near[y]][b];
                    if (far[y] >= 0) seen2 += three[far[y]][near[y]][b];
                }
                float sum = 0;
                for (int b = 0; b < kinds; b++) {
                    float side = !seen1 ? !b : pair[near[y]][b] / (float)seen1, over = 1;
                    if (seen2) side = .15f * side + .85f * three[far[y]][near[y]][b] / seen2;
                    side += 1e-7f + (near[y] >= 0 ? after[near[y]][b] : 0);
                    if (y) {
                        over = 0;
                        for (int a = 0; a < kinds; a++)
                            over += chance[y - 1][a] * under[a][b];
                        over *= total / (float)count[b];
                    }
                    sum += chance[y][b] = side * over;
                }
                for (int b = 0; b < kinds; b++) chance[y][b] /= sum;
            }
            int b = -1;
            for (int y = ROWS - 1; y >= 0; y--) {
                float w[KINDS], sum = 0;
                for (int a = 0; a < kinds; a++)
                    sum += w[a] = chance[y][a] * (b < 0 ? 1 : under[a][b]);
                float r = roll() * sum;
                int a = 0;
                while (a < kinds - 1 && (r -= w[a]) >= 0) a++;
                b = a;
                out[y][n] = id[b];
                far[y] = near[y];
                near[y] = b;
            }
        }
        /* as crowded as the picture, at each height, near the picture and far from it */
        float off = 0;
        for (int part = 0; part < 3; part++) {
            float filled[BANDS] = {0};
            for (int y = 0; y < ROWS; y++)
                for (int n = part * GROWN / 3; n < (part + 1) * GROWN / 3; n++) filled[y * BANDS / ROWS] += (out[y][n] != blank) * 3.0f / GROWN;
            for (int i = 0; i < BANDS; i++) off += (filled[i] - wanted[i]) * (filled[i] - wanted[i]);
        }
        if (off < least) { least = off; memcpy(best, out, sizeof out); }
    }
}

/* Tiles beside name table `page`: left (0) or right (1), nearest first. They
 * stay as they are until the outermost columns of the table change. */
const uint16_t (*grown(int page, const uint16_t g[30][32], int right))[GROWN] {
    static uint16_t kept[2][2][ROWS][GROWN], edge[2][ROWS][4];
    static uint8_t known[2];
    uint16_t now[ROWS][4];
    for (int y = 0; y < ROWS; y++)
        for (int i = 0; i < 4; i++) now[y][i] = g[y][i < 2 ? i : COLS - 4 + i];
    if (!known[page] || memcmp(now, edge[page], sizeof now)) {
        known[page] = 1;
        memcpy(edge[page], now, sizeof now);
        int blank = blank_of(g), strewn = scattered(g, blank);
        if (strewn && repeated(g, 0, kept[page][0]) && repeated(g, 1, kept[page][1])) return kept[page][right];
        if (strewn && place_things(g, blank, kept[page][0], kept[page][1])) return kept[page][right];
        learn(g, 1);
        for (int side = 0; side < 2; side++) {
            if (strewn) scatter_side(g, side, blank, kept[page][side]);
            else grow_side(g, side, kept[page][side]);
        }
        learn(g, 0);
    }
    return kept[page][right];
}
