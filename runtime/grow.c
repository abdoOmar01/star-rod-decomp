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

/* Tiles beside name table `page`: left (0) or right (1), nearest first. They
 * stay as they are until the outermost columns of the table change. */
const uint16_t (*grown(int page, const uint16_t g[30][32], int right))[GROWN] {
    static uint16_t kept[2][2][ROWS][GROWN], edge[2][2][ROWS][2];
    static uint8_t known[2][2];
    uint16_t now[ROWS][2];
    for (int y = 0; y < ROWS; y++) {
        now[y][0] = g[y][right ? COLS - 1 : 0];
        now[y][1] = g[y][right ? COLS - 2 : 1];
    }
    if (!known[page][right] || memcmp(now, edge[page][right], sizeof now)) {
        known[page][right] = 1;
        memcpy(edge[page][right], now, sizeof now);
        learn(g, 1);
        grow_side(g, right, kept[page][right]);
        learn(g, 0);
    }
    return kept[page][right];
}
