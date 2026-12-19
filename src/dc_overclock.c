/* SNES CPU overclock for the recompiled code.
 *
 * Every compiled block charges master clocks per CPU cycle: 6 in FastROM
 * banks, 8 otherwise (tools/post_generate.py points those constants at
 * g_bb_mclk). The game's main loop is paced by vblank and normally takes two
 * fields; in busy scenes -- and more so with the widescreen margins, whose
 * objects the game also has to move and sort -- an update overruns into a
 * third field and the game slows down, as it would on the console.
 * Charging fewer clocks per cycle gives the CPU more work per field, the way
 * an emulator's CPU overclock does. Default: the console's clocks.
 *
 * SNESRECOMP_OVERCLOCK=<percent> (e.g. 150) overrides the setting. */
#include <stdint.h>
#include <stdlib.h>

unsigned char g_bb_mclk[2] = {8, 6};

void DcOverclockSet(int percent) {
    const char *e = getenv("SNESRECOMP_OVERCLOCK");
    if (e && *e) percent = atoi(e);
    if (percent < 100) percent = 100;
    if (percent > 400) percent = 400;
    /* Rounded, never below 1 clock a cycle. */
    int slow = (8 * 100 + percent / 2) / percent;
    int fast = (6 * 100 + percent / 2) / percent;
    g_bb_mclk[0] = (unsigned char)(slow < 1 ? 1 : slow);
    g_bb_mclk[1] = (unsigned char)(fast < 1 ? 1 : fast);
}
