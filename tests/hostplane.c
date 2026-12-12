/* host test for src/lfc/plane.h: which plane LFC times flips on */
#include <stdio.h>
#include "../src/lfc/plane.h"

static int fails;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL: %s\n", m); fails++; } else printf("ok: %s\n", m); } while (0)

int main(void)
{
    plane_pick_t s = {-1, 0};
    uint32_t h[4] = {0, 0, 0, 0};
    CHECK(plane_pick(&s, -1, h, 4) == -1, "nothing flips: no plane");
    h[0] = 40; h[1] = 111;
    CHECK(plane_pick(&s, -1, h, 4) == 1, "first pick: the plane that flips most (game, 111/s over UI 40/s)");
    h[1] = 25;
    CHECK(plane_pick(&s, 1, h, 4) == 1, "game dips to 25/s under the UI's 40/s for 1 s: stays on the game");
    CHECK(plane_pick(&s, 1, h, 4) == 1, "... 2 s: stays");
    h[1] = 90;
    CHECK(plane_pick(&s, 1, h, 4) == 1 && s.lead_s == 0, "game back on top: the lead count resets");
    h[1] = 25;
    plane_pick(&s, 1, h, 4); plane_pick(&s, 1, h, 4);
    CHECK(plane_pick(&s, 1, h, 4) == 0, "another plane flips more for 3 s in a row: the choice moves");
    h[0] = 40; h[1] = 3;
    s.lead = -1; s.lead_s = 0;
    CHECK(plane_pick(&s, 1, h, 4) == 0, "the plane in use stops flipping (< 5/s): the busiest other plane at once");
    h[0] = 2; h[1] = 3;
    CHECK(plane_pick(&s, 0, h, 4) == -1, "nothing flips any more: no plane");
    h[0] = 40; h[1] = 30; h[2] = 50;
    s.lead = -1; s.lead_s = 0;
    plane_pick(&s, 1, h, 4);
    h[2] = 10; h[0] = 60;
    CHECK(plane_pick(&s, 1, h, 4) == 1 && s.lead == 0 && s.lead_s == 1, "a different plane leads: its count starts again");
    printf(fails ? "FAIL\n" : "PASS\n");
    return fails != 0;
}
