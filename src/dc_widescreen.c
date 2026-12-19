/*
 * Beavis and Butt-Head — widescreen scene policy.
 *
 * Adapted from the Demon's Crest host-side policy (dc_widescreen.c), but the
 * guest RAM/HUD/cull addresses in that title do not apply here. Opt-in 16:9:
 *   - Off (default): authentic 256-column 4:3 with side art / backdrop in
 *     any extra window space;
 *   - outside stage gameplay (logos, intro, title, passwords, menus,
 *     cutscenes) every BG layer is clamped, so the authentic picture sits
 *     centered with side art in the margins;
 *   - in stage gameplay BG1/BG2 render into the margins (the extra
 *     horizontal level) while BG3 stays clamped so a HUD or overlay cannot
 *     wrap. If a scene's edges would show wrap garbage, the gameplay gate
 *     keeps it clamped (side-art fallback).
 *
 * Fase 1/2 of docs/WIDESCREEN_PLAN.md (template notes, DC-specific HUD):
 *   - outside stage gameplay every BG layer is clamped;
 *   - in DC stage gameplay BG1/BG2 widened while BG3 status bar stayed native.
 *
 * Fase 3: the margins are served from the framework's world-keyed tilemap
 * store (snes/ws_shadow.c) instead of the streamed VRAM window. That store
 * is the "bigger framebuffer" this game needs: 4096x512 tiles, keyed by the
 * world camera, fed by the native viewport sweep AND by the game's own VRAM
 * uploads at write time (WsShadowOnVramWrite) — so content the game stages
 * ahead of the view is available to the margins the moment it is written.
 * Without it, a scroll shows the streamed window's stale columns in the
 * gutter until the game rewrites them.
 *
 * PpuSetExtraSpaceCentered is deliberately NOT used here: it renders the
 * native columns without writing the side margins at all (the caller would
 * have to clear them), so a reused host buffer would show the previous
 * scene's pixels there.
 */

#include "dc_widescreen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "desktop/config.h"
#include "snes/ppu.h"
#include "snes/snes.h"
#include "snes/cart.h"
#include "snes/ws_shadow.h"
#include "snes/interp_bridge.h"
#include "widescreen.h"

extern Ppu *g_ppu;
extern Snes *g_snes;
extern int snes_frame_counter;
extern uint8_t g_ram[0x20000];

/* ------------------- Margin columns from the level map -------------------
 *
 * Stage BG1/BG2 tilemaps are 64x32 rings, and the game streams exactly one
 * new column, at screen x 256 (just past the 4:3 right edge), each time
 * its camera crosses a tile. A 16:9 margin needs ~9 columns beyond that,
 * so the leading margin showed whatever the ring held from 512 px earlier
 * (stairs beside the fish tank, a second DANGER PIRANHAS sign). The
 * world-keyed history store could not help: the leading side has never
 * been on screen.
 *
 * The game's own column builder ($00:F7F2 -> $00:F852) shows the level
 * format, and every margin tile can be computed the same way:
 *
 *   per layer context (X = 0 and X = $1E):
 *     $1838,X / $183A,X  camera tile column / row (world)
 *     $1844,X / $1845,X  their ring slots in the VRAM tilemap
 *   layer A: VRAM map $1726, metatile map ptr $1864, metatile tiles $1867,
 *            header via $1703, tile OR 0
 *   layer B: VRAM map $1728, ptrs $186A / $186D, header via $1705,
 *            tile OR $1722
 *   header ptr  = 24-bit at $00:(word at $82:0006+[$1703])
 *   W           = word at [header]          (map width, metatiles)
 *   metatile    = word at [map + ((tx>>1 & $7FE) mod 2W) + 2*W*(ty>>2)]
 *   tile word   = word at [tiles + metatile + (ty&3)*8 + (tx&3)*2] | OR
 *
 * Checked against the game's VRAM: every visible tile of both layers on
 * all four levels matched (one door tile the game had changed at runtime).
 *
 * The margins are served through the PPU's margin hook
 * (WsShadowSetMarginProvider): for a margin tile the renderer passes the
 * tilemap word it would read; its ring slot, against the camera context,
 * gives the world column and row, and the tile is computed from the live
 * level map. The 32 visible columns keep the game's VRAM tile, so tiles it
 * changed at runtime show as drawn. Nothing is written to VRAM:
 * the 4:3 picture and the guest cannot be affected, and nothing goes stale
 * across a scene change or a save-state load.
 * SNESRECOMP_WS_MARGIN_FILL=0 turns this off. */

typedef struct MarginLayer {
    uint16_t vbase_adr, map_adr, tiles_adr, level_adr, or_adr;
    uint8_t ctx;                   /* X offset into $1838.. */
} MarginLayer;

static const MarginLayer kMarginLayers[2] = {
    {0x1726, 0x1864, 0x1867, 0x1703, 0, 0x00},
    {0x1728, 0x186A, 0x186D, 0x1705, 0x1722, 0x1E},
};

static uint8_t MgPeek(uint32_t a24) {
    const uint8_t bank = (uint8_t)(a24 >> 16);
    const uint16_t adr = (uint16_t)a24;
    if (bank == 0x7E || bank == 0x7F)
        return g_ram[((uint32_t)(bank - 0x7E) << 16) | adr];
    if (!(bank & 0x40) && adr < 0x2000)
        return g_ram[adr];
    if (adr >= 0x8000 && g_snes && g_snes->cart && g_snes->cart->rom &&
        g_snes->cart->romSize) {
        uint32_t off = ((uint32_t)(bank & 0x7F) << 15) | (adr & 0x7FFF);
        return g_snes->cart->rom[off % g_snes->cart->romSize];
    }
    return 0;  /* MMIO / SRAM: never read for real here */
}
static uint16_t MgPeek16(uint32_t a24) {
    return (uint16_t)(MgPeek(a24) | (MgPeek((a24 + 1) & 0xFFFFFF) << 8));
}
static uint16_t Wram16(uint16_t adr) {
    return (uint16_t)(g_ram[adr] | (g_ram[(uint16_t)(adr + 1)] << 8));
}
static uint32_t Wram24(uint16_t adr) {
    return Wram16(adr) | ((uint32_t)g_ram[(uint16_t)(adr + 2)] << 16);
}

typedef struct MarginParams {
    uint32_t map, tiles;
    uint16_t width, or_bits;
} MarginParams;

static bool DcMarginParams(const MarginLayer *L, MarginParams *p) {
    const uint16_t lvl = Wram16(L->level_adr);
    const uint16_t hdr_at = MgPeek16(0x820000u | (uint16_t)(0x0006 + lvl));
    const uint32_t hdr = MgPeek16(hdr_at) | ((uint32_t)MgPeek((uint16_t)(hdr_at + 2)) << 16);
    p->map = Wram24(L->map_adr);
    p->tiles = Wram24(L->tiles_adr);
    p->width = MgPeek16(hdr);
    p->or_bits = L->or_adr ? Wram16(L->or_adr) : 0;
    return p->width != 0 && p->width < 0x2000;
}

/* $00:F852, including the signed 16x8 multiplier it borrows ($211B/$211C). */
static uint16_t DcMarginTile(const MarginParams *p, uint16_t tx, uint16_t ty) {
    const int16_t w = (int16_t)p->width;
    const int8_t row = (int8_t)(uint8_t)(ty >> 2);
    const uint16_t prod = (uint16_t)((int32_t)w * row);
    const uint16_t wrap = (uint16_t)(p->width * 2);
    uint16_t col = (uint16_t)((tx >> 1) & 0x7FE);
    if (wrap) col = (uint16_t)(col % wrap);
    const uint16_t y = (uint16_t)(col + prod + prod);
    const uint16_t mt = MgPeek16((p->map + y) & 0xFFFFFF);
    const uint16_t y2 = (uint16_t)(mt + (ty & 3) * 8 + (tx & 3) * 2);
    return (uint16_t)(MgPeek16((p->tiles + y2) & 0xFFFFFF) | p->or_bits);
}

/* This frame's view of each BG layer that has a level-map context. Taken
 * between frames, read by the raster (possibly from several threads). */
enum { kMarginRelMax = 56 };   /* tile columns beyond either native edge:
                                * 48:9 needs ~52 (400 px), plus slack */
typedef struct MarginView {
    bool on;
    uint16_t vbase, cam_tx, cam_ty;
    int32_t end_tx;          /* the stage's last tile column + 1 */
    uint8_t slot_c0, slot_r0;
    MarginParams p;
    /* The margin columns' tiles, computed once per frame: the renderer asks
     * for each tile on every one of its 8 pixel rows, from several threads.
     * Indexed by column offset from the camera, not by ring slot: past ~16
     * columns a side (21:9, 32:9) two margin columns share a slot of the
     * 64-column ring. */
    uint16_t tile[32][32 + 2 * kMarginRelMax];   /* [slot row][rel + kMarginRelMax] */
    int reach;               /* columns filled each side (DcMarginPrecompute) */
} MarginView;
static MarginView s_view[4];

static int DcFloorDiv8(int v) { return v >= 0 ? v >> 3 : -((7 - v) >> 3); }

/* The column offset (from the camera's first column) of the chunk at
 * screen_x: its ring slot gives the offset mod 64, the screen position
 * which of those. `h` is the renderer's own scroll for the line; it can
 * trail the camera context by a column (the context moves first). */
static int DcMarginRel(const MarginView *v, int screen_x, uint16_t h, int slot_col) {
    int lead = (((h >> 3) & 63) - v->slot_c0) & 63;
    if (lead >= 32) lead -= 64;
    const int approx = DcFloorDiv8(screen_x + (h & 7)) + lead;
    int d = ((slot_col - v->slot_c0) - approx) & 63;
    if (d >= 32) d -= 64;
    return approx + d;
}

static uint16_t DcMarginTileAt(const MarginView *v, int rel, int row_rel);

static uint16_t DcMarginTileFn(int bg, int screen_x, uint16_t h, uint16_t map_word,
                               uint16_t real_tile) {
    const MarginView *v = &s_view[bg & 3];
    if (!v->on) return real_tile;
    const uint16_t off = (uint16_t)(map_word - v->vbase);
    if (off >= 0x800) return real_tile;
    const int slot_col = (off & 31) | ((off & 0x400) ? 32 : 0);
    const int slot_row = (off >> 5) & 31;
    const int rel = DcMarginRel(v, screen_x, h, slot_col);
    /* Every chunk asked about lies wholly outside the native 256 columns,
     * so it is always the model's. VRAM is not trusted even next to the
     * edge: the camera context moves a tile before that column's DMA
     * lands, so for a frame the slot holds the ring's old content. */
    if (rel >= -v->reach && rel < 32 + v->reach && (rel < 0 || rel >= 32))
        return v->tile[slot_row][rel + kMarginRelMax];
    return DcMarginTileAt(v, rel, (slot_row - v->slot_r0) & 31);
}

static uint16_t DcVram(uint16_t vbase, int slot_col, int slot_row) {
    const uint16_t adr = (uint16_t)(vbase + (slot_row & 31) * 32 + (slot_col & 31) +
                                    ((slot_col & 32) ? 0x400 : 0));
    return g_ppu->vram[adr & 0x7FFF];
}

/* Snapshot one level-map context for the BGs that show it (a mask); false
 * when no 64-wide BG shows it or the model does not describe what is on
 * screen. The GWAR stage shows one tilemap on BG1 and BG2 both: serving
 * only one of them left the other's margins to the raw 64-column wrap,
 * whose columns past the 36-wide arena are unrelated VRAM. */
static bool DcMarginViewFor(const MarginLayer *L, MarginView *out, uint8_t *bgs_out) {
    const uint16_t vbase = Wram16(L->vbase_adr);
    uint8_t bgs = 0;
    for (int i = 0; i < 2; i++)
        if ((g_ppu->bgXsc[i] & 1) && ((uint16_t)(g_ppu->bgXsc[i] & 0xFC) << 8) == vbase)
            bgs |= (uint8_t)(1u << i);
    if (!bgs) return false;
    MarginView v;
    if (!DcMarginParams(L, &v.p)) return false;
    v.vbase = vbase;
    /* The stage ends where the main layer (A) ends. A narrower layer B
     * repeats across it, as the game's column builder wraps it (the
     * hospital's props layer is 1600 px wide on a 2976 px stage): cut at
     * its own width, the boxes and oxygen tanks of its second pass only
     * appeared as the game streamed them in at the 4:3 edge. */
    v.end_tx = (int32_t)v.p.width * 4;
    if (L != &kMarginLayers[0]) {
        MarginParams a;
        if (DcMarginParams(&kMarginLayers[0], &a) && (int32_t)a.width * 4 > v.end_tx)
            v.end_tx = (int32_t)a.width * 4;
    }
    v.cam_tx = Wram16((uint16_t)(0x1838 + L->ctx));
    v.cam_ty = Wram16((uint16_t)(0x183A + L->ctx));
    v.slot_c0 = g_ram[0x1844 + L->ctx];
    v.slot_r0 = g_ram[0x1845 + L->ctx];
    /* The visible picture is the game's: the model must reproduce it (a
     * minigame or another streamer reads differently). Whole columns, so a
     * screen of identical wall tiles cannot pass by accident; a few tiles
     * the game changed at runtime are allowed. */
    int checked = 0, agree = 0;
    for (int rel = 1; rel < 31; rel += 5)
        for (int r = 0; r < 28; r += 3) {
            checked++;
            if (DcVram(vbase, v.slot_c0 + rel, v.slot_r0 + r) ==
                DcMarginTile(&v.p, (uint16_t)(v.cam_tx + rel), (uint16_t)(v.cam_ty + r)))
                agree++;
        }
    if (agree * 10 < checked * 9) return false;
    v.on = true;
    *out = v;
    *bgs_out = bgs;
    return true;
}

static uint16_t DcMarginTileAt(const MarginView *v, int rel, int row_rel) {
    /* Before the level's first column or past its last there is no level:
     * a transparent tile (the backdrop, painted black after the raster)
     * rather than the map's wrap. */
    const int32_t tx = (int32_t)v->cam_tx + rel;
    if (tx < 0 || tx >= v->end_tx) return 0;
    return DcMarginTile(&v->p, (uint16_t)tx, (uint16_t)(v->cam_ty + row_rel));
}

static void DcMarginPrecompute(MarginView *v) {
    /* Only the columns this width can show (the margin plus two, for the
     * fine scroll and the context's lead). */
    int reach = (g_ws_extra + 7) / 8 + 2;
    if (reach > kMarginRelMax) reach = kMarginRelMax;
    v->reach = reach;
    for (int rel = -reach; rel < 32 + reach; rel++) {
        if (rel >= 0 && rel < 32) continue;
        for (int r = 0; r < 32; r++)
            v->tile[(v->slot_r0 + r) & 31][rel + kMarginRelMax] = DcMarginTileAt(v, rel, r);
    }
}

static bool DcMarginFillEnabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SNESRECOMP_WS_MARGIN_FILL");
        on = !e || e[0] != '0';
    }
    return on != 0;
}

static void DcMarginOff(void) {
    WsShadowSetMarginProvider(NULL, 0);
    for (int i = 0; i < 4; i++) s_view[i].on = false;
}

/* The game sometimes leaves a context mid-update at the end of a frame
 * (the row half moved, the column half not yet). The world<->slot mapping
 * of a scene does not change from frame to frame, so the last view that
 * matched the screen stands in for a few frames; a real scene change keeps
 * failing the check and turns the margins off. */
enum { kMarginKeepFrames = 8 };
static MarginView s_last[2];
static uint8_t s_last_bgs[2];
static int s_last_age[2];

/* Whether context view v is the one tracking BG bg's scroll (its ring slot
 * is the BG's first column). Two contexts drawing into one tilemap (GWAR)
 * each follow their own BG. */
static bool DcViewTracksBg(const MarginView *v, int bg) {
    return ((g_ppu->hScroll[bg] >> 3) & 63) == v->slot_c0;
}

/* Returns the BG layers served from the level map this frame; 0xFF when
 * the margin fill is switched off (the caller then keeps the plain gate). */
static uint8_t DcMarginFill(void) {
    DcMarginOff();
    if (!DcMarginFillEnabled() || !g_ppu || g_ws_extra <= 0) {
        s_last[0].on = s_last[1].on = false;
        return 0xFF;
    }
    uint8_t mask = 0;
    for (int i = 0; i < 2; i++) {
        MarginView v;
        uint8_t bgs;
        if (DcMarginViewFor(&kMarginLayers[i], &v, &bgs)) {
            DcMarginPrecompute(&v);
            s_last[i] = v;
            s_last_bgs[i] = bgs;
            s_last_age[i] = 0;
        } else if (s_last[i].on && ++s_last_age[i] <= kMarginKeepFrames) {
            v = s_last[i];
            bgs = s_last_bgs[i];
        } else {
            s_last[i].on = false;
            continue;
        }
        for (int bg = 0; bg < 2; bg++) {
            if (!((bgs >> bg) & 1)) continue;
            /* Already served by the other context: keep whichever follows
             * this BG's scroll. */
            if (((mask >> bg) & 1) && !DcViewTracksBg(&v, bg) &&
                DcViewTracksBg(&s_view[bg], bg))
                continue;
            s_view[bg] = v;
            mask |= (uint8_t)(1u << bg);
        }
    }
    if (mask) WsShadowSetMarginProvider(DcMarginTileFn, mask);
    return mask;
}

DcRenderAspect g_dc_aspect = DC_ASPECT_ADAPTIVE;

static bool g_cd_stage;          /* latched once a scrolling stage is seen */
/* This frame shows the authentic 256 columns only (logos, title, menus,
 * cutscenes, the GET READY card): paint the margins black after the raster.
 * Left to the clamped layers they showed each screen's own backdrop colour,
 * a different coloured bar on every screen. */
static bool s_black_bars;
/* BG1's scroll when this frame was configured. The black-margin painting
 * runs after the raster, which (pipelined) is during the next guest frame,
 * when the live register already belongs to that frame. */
static uint16_t s_cfg_hscroll0;
/* Sprite X window widening for the emitter hook (tools/post_generate.py):
 * the live side width while a level is on screen in 16:9, else 0. Set
 * between frames, read by the guest during the next one. */
static int s_sprite_margin;

/* Interpreted code with widescreen-dependent operands. The interpreter
 * fetches immediates from the ROM image, so these are rewritten whenever the
 * margin changes (and put back at 0):
 *   $01:9EBF  enemy edge spawn: LDA #$00FF / LDA #$0000 then STA $1B72,Y
 *             (x = 255 or 0, inside the 16:9 picture) -> 255 + m / -m, as
 *             the compiled bank $02 spawns (tools/post_generate.py);
 * Each operand's opcode byte and original value are checked first, so
 * another ROM revision is left alone. */
static void DcRomOperands(int margin) {
    static int applied = -1, usable = -1;
    if (margin == applied || !g_snes || !g_snes->cart || !g_snes->cart->rom ||
        g_snes->cart->romSize < 0x20000)
        return;
    uint8_t *rom = g_snes->cart->rom;
    static const struct { uint32_t off; uint8_t op; uint16_t base; int kind; } kSites[] = {
        {0x9EC2, 0xA9, 0x00FF, 1},   /* $01:9EC1 LDA #$00FF  -> + m */
        {0x9EE7, 0xA9, 0x0000, 2},   /* $01:9EE6 LDA #$0000  -> - m */
        /* The compiled hook sites too (tools/post_generate.py): the same code
         * also runs on the interpreter at times (entered from interpreted
         * code), which then used the 4:3 window -- objects at the margins'
         * edges lost pieces for a frame, read as flashes in the corners. */
        {0x0474B, 0x69, 0x0040, 1},  /* $00:C74A ADC #$0040  -> + m  (object) */
        {0x0474E, 0xC9, 0x0180, 5},  /* $00:C74D CMP #$0180  -> + 2m */
        {0x047B5, 0xC9, 0xFFF1, 2},  /* $00:C7B4 CMP #$FFF1  -> - m  (piece) */
        {0x047BA, 0xC9, 0x0110, 1},  /* $00:C7B9 CMP #$0110  -> + m */
        {0x04896, 0xC9, 0xFFF1, 2},  /* $00:C895 CMP #$FFF1  -> - m  (flipped) */
        {0x0489B, 0xC9, 0x0110, 1},  /* $00:C89A CMP #$0110  -> + m */
        {0x1536F, 0xA9, 0xFFCE, 2},  /* $02:D36E LDA #$FFCE  -> - m  (spawn) */
        {0x15378, 0xA9, 0x0131, 1},  /* $02:D377 LDA #$0131  -> + m */
        {0x15396, 0xA9, 0x00FF, 1},  /* $02:D395 LDA #$00FF  -> + m */
        {0x153A6, 0xA9, 0x0000, 2},  /* $02:D3A5 LDA #$0000  -> - m */
        /* Level-object freeing ($01:FEAD) at screen X outside [-60, 315).
         * (Activation, $02:D138/D13D, is set per entry: DcActOperandHook.) */
        {0x0FEBD, 0xC9, 0x013B, 1},  /* $01:FEBC CMP #$013B  -> + m  (free) */
        {0x0FEC4, 0xC9, 0xFFC4, 2},  /* $01:FEC3 CMP #$FFC4  -> - m */
    };
    enum { N = sizeof(kSites) / sizeof(kSites[0]) };
    if (usable < 0) {
        usable = 1;
        for (int i = 0; i < N; i++) {
            const uint8_t *p = rom + kSites[i].off;
            if (p[-1] != kSites[i].op || (uint16_t)(p[0] | p[1] << 8) != kSites[i].base)
                usable = 0;
        }
        if (!usable) fprintf(stderr, "[cd-ws] widescreen ROM operands not found; left as is\n");
    }
    if (!usable) return;
    for (int i = 0; i < N; i++) {
        uint16_t v = kSites[i].base;
        if (margin) {
            switch (kSites[i].kind) {
            case 1: v = (uint16_t)(v + margin); break;
            case 2: v = (uint16_t)(v - margin); break;
            case 5: v = (uint16_t)(v + 2 * margin); break;
            }
        }
        rom[kSites[i].off] = (uint8_t)v;
        rom[kSites[i].off + 1] = (uint8_t)(v >> 8);
    }
    applied = margin;
}

/* ---- Level-object activation window ----
 * $02:D116 brings a level-map object to life when its camera offset is in
 * [-60, 314); widened by the sprite margin so objects come in from beyond
 * the picture, not inside it. Except encounter markers (kind $26): each
 * sets the camera's stop 81 px past where the camera is when it wakes, so
 * woken early the camera stopped short of its encounter for good. Y is the
 * entry offset into the level's object list (long pointer at DP $3A, 6 bytes
 * an entry: x, y, kind). */
int BbWsSpriteMargin(void);
static uint64_t s_free_cycles;   /* margin work handed back (diagnostics) */
int BbWsActMargin(unsigned d, unsigned y) {
    const int m = BbWsSpriteMargin();
    if (!m) return 0;
    const uint32_t list = (uint32_t)MgPeek16((uint16_t)(d + 0x3A)) |
                          ((uint32_t)MgPeek((uint16_t)(d + 0x3C)) << 16);
    const uint8_t kind = MgPeek((list + (y & 0xFFFF) + 4) & 0xFFFFFF);
    return kind == 0x26 ? 0 : m;
}

/* The same per entry for the interpreter, which reads the operands of
 * CMP #$FFC4 ($02:D138) and CMP #$013A ($02:D13D) from the ROM image. */
static void DcActOperandHook(CpuState *cpu, uint32_t pc24) {
    (void)pc24;
    if (!g_snes || !g_snes->cart || !g_snes->cart->rom || g_snes->cart->romSize < 0x18000)
        return;
    uint8_t *rom = g_snes->cart->rom;
    if (rom[0x15138] != 0xC9 || rom[0x1513D] != 0xC9) return;
    const int a = BbWsActMargin(cpu->D, cpu->Y);
    const uint16_t lo = (uint16_t)(0xFFC4 - a), hi = (uint16_t)(0x013A + a);
    rom[0x15139] = (uint8_t)lo; rom[0x1513A] = (uint8_t)(lo >> 8);
    rom[0x1513E] = (uint8_t)hi; rom[0x1513F] = (uint8_t)(hi >> 8);
}

/* ---- Margin work is free ----
 * The recompiled game counts SNES CPU cycles like the console, and its main
 * loop already runs close to a field: drawing the objects only the margins
 * show added lag frames (the game slowing down) the 4:3 picture never had --
 * a few at 16:9, many at 32:9. $00:C706 draws one object (screen X at
 * $090B); when the authentic window would have dropped it
 * ((x + $40) >= $180), the clock goes back to where the call started. Never
 * behind a point the beam/APU already walked to, nor across a field (a
 * deadline yield or a coroutine suspend), and only on a normal return.
 * SNESRECOMP_WS_FREE=0 charges it like the console, for A/B. */
extern RecompReturn bank_00_C706_M1X0(CpuState *cpu);
RecompReturn BbWsDrawObj(CpuState *cpu) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("SNESRECOMP_WS_FREE"); on = !(e && e[0] == '0'); }
    if (!on || !BbWsSpriteMargin())
        return bank_00_C706_M1X0(cpu);
    const uint16_t x = Wram16(0x090B);
    const bool margin_only = (uint16_t)(x + 0x40) >= 0x180;
    const uint64_t t0 = cpu->master_cycles;
    const int field = snes_frame_counter;
    const RecompReturn r = bank_00_C706_M1X0(cpu);
    if (margin_only && r == RECOMP_RETURN_NORMAL && field == snes_frame_counter &&
        cpu->master_cycles > t0) {
        uint64_t back = t0;
        if (g_snes && back < g_snes->beamMasterLast) back = g_snes->beamMasterLast;
        if (back < cpu->master_cycles) {
            s_free_cycles += cpu->master_cycles - back;
            cpu->master_cycles = back;
        }
    }
    return r;
}

/* ---- Full sprite X (ultrawide) ----
 * OAM holds 9 bits of X: 256.. is the right margin, the values up to 511
 * the left one wrapped. Up to ~120 px a side the two never meet; at 32:9
 * (200+ px) they overlap and only the sprite's real X tells them apart. The
 * emitter's two OAM X stores report it (BbWsOamX: injected into the compiled
 * code, and an interpreter pre-opcode hook for when it runs there); before
 * each raster every OAM slot whose low X byte and 9th bit match a record
 * gets its side as the PPU's right-margin hint, with strict decoding. Two
 * emitter runs are kept, as the OAM on screen may be the previous run's. */
typedef struct OamRec { int16_t x; uint8_t lo, hi, set; } OamRec;
static OamRec s_oamrec[2][128];
static int s_oamgen, s_oam_last_slot = -1;

void BbWsOamX(unsigned buf_offset, unsigned a) {
    const int slot = (int)(buf_offset & 0x1FF) >> 2;
    if (slot <= s_oam_last_slot) {           /* a new emitter run */
        s_oamgen ^= 1;
        memset(s_oamrec[s_oamgen], 0, sizeof(s_oamrec[0]));
    }
    s_oam_last_slot = slot;
    OamRec *r = &s_oamrec[s_oamgen][slot];
    r->x = (int16_t)(uint16_t)a;
    r->lo = (uint8_t)a;
    r->hi = (uint8_t)(((a >> 8) & 0xFF) != 0);
    r->set = 1;
}

static void DcOamStoreHook(CpuState *cpu, uint32_t pc24) {
    (void)pc24;
    BbWsOamX(cpu->X, cpu->A);
}

static void DcOamHooksInstall(void) {
    static bool done;
    if (done) return;
    done = true;
    static const uint32_t kPcs[] = {0x00C7D4, 0x80C7D4, 0x00C900, 0x80C900};
    for (int i = 0; i < 4; i++) interp_bridge_add_pre_opcode_hook(kPcs[i], DcOamStoreHook);
    interp_bridge_add_pre_opcode_hook(0x02D138, DcActOperandHook);
    interp_bridge_add_pre_opcode_hook(0x82D138, DcActOperandHook);
}

static void DcOamHints(void) {
    memset(g_ppu->wsOamRightHint, 0, sizeof(g_ppu->wsOamRightHint));
    memset(g_ppu->wsOamFullXValid, 0, sizeof(g_ppu->wsOamFullXValid));
    const bool strict = s_sprite_margin > 112;
    g_ppu->wsOamRightHintStrict = strict ? 1 : 0;
    if (!strict) return;
    for (int k = 0; k < 128; k++) {
        const uint8_t lo = (uint8_t)g_ppu->oam[k * 2];
        const uint8_t hi = (uint8_t)((g_ppu->highOam[k >> 2] >> ((k & 3) * 2)) & 1);
        for (int g = 0; g < 2; g++) {
            const OamRec *r = &s_oamrec[s_oamgen ^ g][k];
            if (r->set && r->lo == lo && r->hi == hi) {
                if (r->x >= 256)
                    g_ppu->wsOamRightHint[k >> 3] |= (uint8_t)(1u << (k & 7));
                g_ppu->wsOamFullX[k] = r->x;
                g_ppu->wsOamFullXValid[k >> 3] |= (uint8_t)(1u << (k & 7));
                break;
            }
        }
    }
}

int BbWsSpriteMargin(void) {
    static int off = -1;  /* SNESRECOMP_WS_SPRITES=0: authentic window, for A/B */
    if (off < 0) { const char *e = getenv("SNESRECOMP_WS_SPRITES"); off = e && e[0] == '0'; }
    return off ? 0 : s_sprite_margin;
}
static uint16_t g_cd_last_h = 0xFFFF;
static int g_cd_still_frames;

void DcWidescreenStateLoaded(void) {
    DcMarginOff();
    s_last[0].on = s_last[1].on = false;
}

void DcWidescreenReset(void) {
    DcMarginOff();
    s_last[0].on = s_last[1].on = false;
    g_dc_aspect = DC_ASPECT_16_9;
    g_cd_stage = false;
    g_cd_last_h = 0xFFFF;
    g_cd_still_frames = 0;
}

/*
 * Gameplay gate for Beavis and Butt-Head (not Demon's Crest $8D / $00FB).
 *
 * A scrolling Mode-0/1 playfield with BG1 and sprites is treated as a stage
 * once the camera has moved, or immediately if a playfield tilemap is 64
 * tiles wide (real extra columns exist in VRAM). Title, menus, passwords
 * and other static bounded screens stay clamped (side art). Returning to a
 * fully static, 32-wide, zero-scroll screen for ~1.5 s drops the latch so
 * the title after a reset does not stay widened.
 * SNESRECOMP_WS_GATE=1/0 forces the verdict for A/B captures.
 */
static bool DcStageGameplay(void) {
    static int forced = -2;
    if (forced == -2) {
        const char *env = getenv("SNESRECOMP_WS_GATE");
        forced = env && env[0] ? (env[0] != '0') : -1;
    }
    if (forced >= 0)
        return forced != 0;
    if (!g_ppu)
        return false;
    if (g_ppu->inidisp & 0x80)
        return false;
    /* No brightness rule: the pause screen dims the stage (INIDISP < 8) and
     * must stay full width; fades likewise. What is a stage is settled by
     * the level-map check (DcMarginFill). */

    const int mode = g_ppu->bgmode & 7;
    const uint8_t main_on = g_ppu->screenEnabled[0];
    const bool bg1 = (main_on & 0x01) != 0;
    const bool obj = (main_on & 0x10) != 0;
    const bool wide0 = (g_ppu->bgXsc[0] & 1) != 0;
    const bool wide1 = (g_ppu->bgXsc[1] & 1) != 0;
    const uint16_t h0 = g_ppu->hScroll[0];
    const bool moved = (g_cd_last_h != 0xFFFF && h0 != g_cd_last_h);
    g_cd_last_h = h0;

    /* Mode 7 / high-color screens in this title are bounded art, not stages. */
    if (mode >= 3) {
        g_cd_stage = false;
        g_cd_still_frames = 0;
        return false;
    }
    if (!bg1 || !obj) {
        g_cd_stage = false;
        g_cd_still_frames = 0;
        return false;
    }

    if (wide0 || wide1 || moved)
        g_cd_stage = true;

    const bool zero_scroll = ((g_ppu->hScroll[0] | g_ppu->hScroll[1] |
                               g_ppu->vScroll[0] | g_ppu->vScroll[1]) & 0x3FF) == 0;
    if (g_cd_stage && zero_scroll && !wide0 && !wide1 && !moved) {
        if (++g_cd_still_frames > 90)
            g_cd_stage = false;
    } else {
        g_cd_still_frames = 0;
    }
    return g_cd_stage;
}

static void DcClearPolicies(void) {
    PpuSetWidescreenLayerClamp(g_ppu, 0);
    PpuSetWidescreenLayerMask(g_ppu, 0);
    PpuSetWidescreenBg3Widen(g_ppu, 0);
    PpuSetWsHudOamShiftRange(g_ppu, 0, 0);
    PpuSetWsHudOamShiftRange2(g_ppu, 0, 0);
    PpuSetWidescreenHudSplit(g_ppu, 0, 0, 0);
    PpuSetWidescreenLayerElasticBand(g_ppu, 2, 0, 0, NULL, 0);
    PpuSetIgnoreForcedBlank(g_ppu, false);
    PpuSetWidescreenLineEnhancer(g_ppu, NULL, NULL);
}

/* History retention window per side, in tiles. The widest margin is 213px
 * at 32:9 (~27 tiles); 32 covers the whole visible gutter plus the write
 * capture's ahead-of-view chunk staging. */
enum { DC_WS_KEEP_TILES = 32 };

/* Margin history switch, DEFAULT OFF (2026-10-18).
 *
 * The world-keyed store is fed by the native viewport sweep and by the
 * game's VRAM uploads, but ground-truth checks (a 256px camera shift with
 * the frame buffer as oracle) show its world keys do not match Demon's
 * Crest's actual tilemap window: the west (trailing) margin differed from
 * the same world region when it later became native in ~65% of pixels, the
 * east margin in ~78%. The margins then scroll at the right rate but show
 * the wrong section, which reads as a visibly different band. The
 * framework's model assumes a ring window anchored at the pixel scroll;
 * this game's streamer (and likely its per-line HDMA scrolls) does not
 * satisfy it. Until the window rule is derived, the raw streamed VRAM is
 * the better default: wrong content in the trailing gutter, but motion
 * identical to the rest of the screen.
 *
 * SNESRECOMP_WS_HISTORY=1 re-enables the history path for experiments. */
static bool DcHistoryEnabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *env = getenv("SNESRECOMP_WS_HISTORY");
        /* Default OFF: the store keys this game's layers by the live
         * 10-bit hScroll, which aliases every 1024 px of a longer stage, and
         * served the wrong scenery to the margins. The margin columns come
         * from the level map instead (DcMarginFill). SNESRECOMP_WS_HISTORY=1
         * turns it back on. */
        enabled = env && env[0] == '1';
    }
    return enabled != 0;
}

/*
 * Register one BG layer for world-keyed margin history. `world_x/y` is the
 * layer's own world origin (the game's 16-bit camera/parallax mirror); the
 * PPU's live scroll supplies the VRAM window phase (P1: phase from the PPU,
 * high bits from the game mirror). Must run every frame: the registration
 * only lives for the frame the sweep consumes.
 */
static void DcRegisterLayerHistory(int layer, uint16_t world_x,
                                   uint16_t world_y) {
    WsShadowSetWorld(layer, world_x, world_y);
    WsShadowSetScroll(layer, g_ppu->hScroll[layer], g_ppu->vScroll[layer]);
    /* World-row keys (no retainHistory): the viewport sweep and the
     * write-time capture then use the same Y key space. The retainHistory
     * variant keys Y by viewport row, which the write capture does not
     * (it uses world rows), so ahead-of-view uploads would never be read.
     * Demon's Crest has no elevator-style viewport rewrite to model. */
    WsShadowSetRetainHistory(layer, false);
}

/* Optional margin accounting: SNESRECOMP_WS_STATS=1 prints hit/miss and
 * fallback counters every 600 frames. A raw fallback is the case history
 * could not answer and the streamed VRAM window was used as-is. */
static void DcMaybePrintMarginStats(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *env = getenv("SNESRECOMP_WS_STATS");
        enabled = env && env[0] && env[0] != '0';
    }
    if (!enabled)
        return;
    static unsigned frames;
    if (++frames % 600)
        return;
    WsShadowMarginStat bg1, bg2;
    WsShadowGetMarginStats(0, &bg1);
    WsShadowGetMarginStats(1, &bg2);
    fprintf(stderr,
            "[ws] bg1 w=%llu/%llu e=%llu/%llu raw=%llu/%llu fold=%llu/%llu | "
            "bg2 w=%llu/%llu e=%llu/%llu raw=%llu/%llu fold=%llu/%llu\n",
            (unsigned long long)bg1.westHit, (unsigned long long)bg1.westMiss,
            (unsigned long long)bg1.eastHit, (unsigned long long)bg1.eastMiss,
            (unsigned long long)bg1.westRawFallback,
            (unsigned long long)bg1.eastRawFallback,
            (unsigned long long)bg1.westFold, (unsigned long long)bg1.eastFold,
            (unsigned long long)bg2.westHit, (unsigned long long)bg2.westMiss,
            (unsigned long long)bg2.eastHit, (unsigned long long)bg2.eastMiss,
            (unsigned long long)bg2.westRawFallback,
            (unsigned long long)bg2.eastRawFallback,
            (unsigned long long)bg2.westFold, (unsigned long long)bg2.eastFold);
}

/* ───────────────────────── Fase 6: status bar (BG3) ───────────────────────
 *
 * BG3 carries only the status bar: a left-anchored strip in the upper-left.
 * The VRAM map ($5800, 32x32) holds it on rows 1..5 (native y 8..47) at map
 * columns 3..29 (native x 24..239) — measured from a save-state dump; the rest
 * of the map is empty. In the widened field the bar would sit at native x 24,
 * leaving the whole left margin empty to its left.
 *
 * On the bar's scanlines BG3 is remapped as ONE RIGID segment shifted left by
 * the live margin (source [0,256) -> destination [-margin, 256-margin)): the
 * bar hugs the left edge of the widened field, and every column the remap does
 * not cover stays transparent, so the scenery shows through where the bar used
 * to sit. Below the band BG3 keeps its authentic position.
 *
 * The band is re-applied every frame (ppu_reset zeroes it). margin 0 is the
 * identity remap, i.e. the authentic 4:3 layout; SNESRECOMP_WS_HUD=0 disables
 * it. BG3 must be allowed into the widened line (PpuSetWidescreenBg3Widen) for
 * the band to be live: PpuWidescreenLayerExtra gates it, and the band's merge
 * then ignores the layer's own margin content and copies only the shifted
 * source span. That is also why BG3 is no longer clamped in gameplay — the
 * remap, not the clamp, keeps it in place.
 */
enum {
    DC_HUD_BAND_Y0 = 0,
    DC_HUD_BAND_Y1 = 48,
};

static int DcHudAnchorEnabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *env = getenv("SNESRECOMP_WS_HUD");
        /* Default off: Beavis and Butt-Head does not use Demon's Crest's BG3 band. */
        enabled = env && env[0] ? (env[0] != '0') : 0;
    }
    return enabled;
}

static void DcAnchorStatusBar(void) {
    int m = g_ws_extra;
    if (!DcHudAnchorEnabled() || m <= 0) {
        PpuSetWidescreenBg3Widen(g_ppu, 0);
        PpuSetWidescreenLayerElasticBand(g_ppu, 2, 0, 0, NULL, 0);
        return;
    }
    if (m > kPpuExtraLeftRight)
        m = kPpuExtraLeftRight;
    /* The elastic band places the bar by remapping BG3's own columns, but the
     * band's merge only reaches the margins when BG3 is allowed to widen on
     * those scanlines. Widen BG3 ONLY on the band's rows: the dialogue box
     * lives on the same layer below it, and widening those rows wrapped its
     * options into the left margin ("NO" at x=0). */
    PpuSetWidescreenBg3WidenRange(g_ppu, 1, DC_HUD_BAND_Y1);
    PpuWsElasticSeg seg;
    seg.srcX0 = 0;
    seg.srcX1 = 256;
    seg.dstX0 = (int16_t)(-m);
    seg.dstX1 = (int16_t)(256 - m);
    PpuSetWidescreenLayerElasticBand(g_ppu, 2, DC_HUD_BAND_Y0, DC_HUD_BAND_Y1,
                                     &seg, 1);
}

/* Fase 7-ish (2026-10-19): the game covers its per-frame uploads with INIDISP
 * forced blank ($2100 = $80) and a "present" task unblanks later. This frame
 * model runs the CPU half before the raster walk, so the upload is never
 * visible; replaying the blank only darkens the first N visible lines, and N
 * varies with the frame's work (the top-of-screen band flicker the owner
 * reported). PpuSetIgnoreForcedBlank drops those writes from the render
 * replay while leaving brightness fades alone. Gameplay only: transitional
 * fields keep the authentic blank. SNESRECOMP_WS_NOBLANK=0 disables it. */
static int DcNoBlankEnabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *env = getenv("SNESRECOMP_WS_NOBLANK");
        enabled = env && env[0] ? (env[0] != '0') : 1;
    }
    return enabled;
}

static void DcWidescreenConfigureFrameInner(void);

void DcWidescreenConfigureFrame(void) {
    DcOamHooksInstall();
    DcWidescreenConfigureFrameInner();
    if (g_ppu) DcOamHints();
    /* SNESRECOMP_WS_TRACE=1: log every change of the margin state. */
    static int trace = -1, last = -1;
    if (trace < 0) { const char *e = getenv("SNESRECOMP_WS_TRACE"); trace = e && *e == '1'; }
    if (trace) {
        int st = (s_black_bars ? 0x100 : 0) | (s_view[0].on ? 1 : 0) | (s_view[1].on ? 2 : 0) |
                 (s_last_age[0] ? 0x10 : 0) | (s_last_age[1] ? 0x20 : 0);
        if (st != last)
            fprintf(stderr, "[ws-trace] f%u bars=%d bg1=%d bg2=%d stale1=%d stale2=%d\n",
                    (unsigned)snes_frame_counter, !!(st & 0x100), st & 1, !!(st & 2),
                    !!(st & 0x10), !!(st & 0x20));
        last = st;
    }
    DcRomOperands(BbWsSpriteMargin());
}

static void DcWidescreenConfigureFrameInner(void) {
    if (!g_ppu)
        return;
    s_cfg_hscroll0 = g_ppu->hScroll[0];

    if (!DcDisplay_IsWidescreenEnabled() || !DcDisplay_IsWidescreenActive()) {
        s_black_bars = false;
        s_sprite_margin = 0;
        DcClearPolicies();
        WsShadowDeactivate();
        DcMarginOff();
        /* The upload-cover policy (transient forced blank + HDMA disable
         * around the game's per-frame upload) is a frame-model correction,
         * not a display width: keep it active at 4:3 and in every scene. The
         * replay keeps a real field-long blank (no later unblank). */
        PpuSetIgnoreForcedBlank(g_ppu, DcNoBlankEnabled());
        return;
    }

    /* A stage is a screen the level map reproduces. The scroll/size gate
     * alone also took the title (MTV heads, 64-wide map) and the scrolling
     * disclaimer for gameplay, and widened them into their own wrap. */
    const bool gate = DcStageGameplay();
    const uint8_t views = gate ? DcMarginFill() : 0;
    s_sprite_margin = 0;
    if (!gate || views == 0) {
        s_black_bars = true;
        /* Bounded screens: clamp every BG layer (bits 0-2 = BG1-BG3) so the
         * authentic picture stays centered and the margins show only the
         * backdrop. The host's symmetric PpuSetExtraSpace still writes the
         * whole row, so no stale margin pixels survive a scene change. */
        DcMarginOff();
        PpuSetWidescreenLayerClamp(g_ppu, 0x07);
        PpuSetWidescreenLayerMask(g_ppu, 0);
        PpuSetWidescreenBg3Widen(g_ppu, 0);
        PpuSetWsHudOamShiftRange(g_ppu, 0, 0);
        PpuSetWsHudOamShiftRange2(g_ppu, 0, 0);
        PpuSetWidescreenLayerElasticBand(g_ppu, 2, 0, 0, NULL, 0);
        PpuSetIgnoreForcedBlank(g_ppu, DcNoBlankEnabled());
        PpuSetWidescreenLineEnhancer(g_ppu, NULL, NULL);
        return;
    }

    /* Stage gameplay: BG1/BG2 extend into the margins (true extra level,
     * not side art). BG3 stays clamped so a HUD/overlay cannot wrap. The
     * Demon's Crest status-bar remap is not used: this title's HUD is not
     * that BG3 band. World-keyed history uses each layer's live PPU scroll
     * as its origin (no DC camera RAM mirrors here). */
    /* BG3 stays clamped (HUD). A 32-wide BG1/BG2 has nothing beyond the
     * native 256 columns but its own wrap: in this game that is only the
     * "GET READY DUDE" card between scenes (every stage map is 64 wide),
     * whose text then repeated into the margins. Backdrop instead. */
    uint8_t clamp = 0x04;
    if (!(g_ppu->bgXsc[0] & 1)) clamp |= 0x01;
    if (!(g_ppu->bgXsc[1] & 1)) clamp |= 0x02;
    s_black_bars = (clamp & 0x03) == 0x03;  /* nothing widens: the GET READY card */
    /* Sprites follow the widened picture. Past ~120 px a side the two
     * margins share 9-bit OAM X values, and past ~240 px X no longer fits in
     * 9 bits at all: DcOamHints hands the PPU each sprite's full X. */
    if (!s_black_bars)
        s_sprite_margin = g_ws_extra > kPpuExtraLeftRight ? kPpuExtraLeftRight
                                                          : (g_ws_extra > 0 ? g_ws_extra : 0);
    PpuSetWidescreenLayerClamp(g_ppu, clamp);
    PpuSetWidescreenLayerMask(g_ppu, 0);
    PpuSetWidescreenBg3Widen(g_ppu, 0);
    PpuSetWsHudOamShiftRange(g_ppu, 0, 0);
    PpuSetWsHudOamShiftRange2(g_ppu, 0, 0);
    PpuSetWidescreenLayerElasticBand(g_ppu, 2, 0, 0, NULL, 0);
    PpuSetWidescreenLineEnhancer(g_ppu, NULL, NULL);
    PpuSetIgnoreForcedBlank(g_ppu, DcNoBlankEnabled());
    DcAnchorStatusBar(); /* no-op unless SNESRECOMP_WS_HUD=1 */

    if (DcHistoryEnabled()) {
        DcRegisterLayerHistory(0, g_ppu->hScroll[0], g_ppu->vScroll[0]);
        DcRegisterLayerHistory(1, g_ppu->hScroll[1], g_ppu->vScroll[1]);
    }

    static unsigned dbg;
    if (getenv("SNESRECOMP_WS_DEBUG") && (++dbg % 60) == 1) {
        fprintf(stderr,
                "[cd-ws] mode=%d inidisp=%02X en=%02X bgXsc=%02X/%02X/%02X "
                "h=%u/%u v=%u/%u extra=%d stage=1\n",
                g_ppu->bgmode & 7, g_ppu->inidisp, g_ppu->screenEnabled[0],
                g_ppu->bgXsc[0], g_ppu->bgXsc[1], g_ppu->bgXsc[2],
                g_ppu->hScroll[0], g_ppu->hScroll[1],
                g_ppu->vScroll[0], g_ppu->vScroll[1], g_ws_extra);
    }
}

void DcWidescreenAfterRaster(void) {
    if (!g_ppu || !DcDisplay_IsWidescreenEnabled())
        return;
    /* Capture this frame's native viewport into the world-keyed store. The
     * game's own VRAM uploads are captured at write time by the framework,
     * so ahead-of-view staging is already in the history. */
    WsShadowFrame(g_ppu);
    DcMaybePrintMarginStats();
    if (!g_ppu->renderBuffer || !g_ppu->extraLeftRight)
        return;
    const int side = g_ppu->extraLeftRight;
    int black_l = 0, black_r = 0;     /* margin columns to paint, per side */
    if (s_black_bars) {
        black_l = black_r = side;
    } else {
        /* Gameplay: the margin beyond either end of the level (BG1's map). */
        for (int bg = 0; bg < 2; bg++) {
            const MarginView *v = &s_view[bg];
            if (!v->on || bg != 0) continue;
            const int32_t cam_px = (int32_t)v->cam_tx * 8;
            int32_t d = ((int32_t)s_cfg_hscroll0 - cam_px) & 511;
            if (d >= 256) d -= 512;
            const int32_t left_px = cam_px + d;   /* world x at screen x 0 */
            const int32_t level_px = (int32_t)v->p.width * 32;
            if (left_px < side) black_l = left_px < 0 ? side : side - left_px;
            if (left_px < 0) black_l = side;
            const int32_t right_px = left_px + 256;
            if (right_px + side > level_px)
                black_r = right_px >= level_px ? side : (int)(right_px + side - level_px);
        }
        if (black_l > side) black_l = side;
        if (black_r > side) black_r = side;
    }
    if (!black_l && !black_r) return;
    for (int y = 0; y < 224; y++) {
        uint32_t *row = (uint32_t *)(g_ppu->renderBuffer + (size_t)y * g_ppu->renderPitch);
        if (black_l) memset(row, 0, (size_t)black_l * 4);
        if (black_r) memset(row + side + 256 + (side - black_r), 0, (size_t)black_r * 4);
    }
}

/* ─────────────────────── Fase 4: objects and sprites ──────────────────────
 *
 * The authentic object loop (bank $82) culls an object when its camera-
 * relative position leaves a fixed window:
 *
 *     dx = objX - camX;   keep if (dx + 0x60) < 0x1C0      (X)
 *     dy = objY - camY;   keep if (dy + 0x60) < 0x1A0      (Y)
 *
 * i.e. dx in [-0x60, 0x160) = [-96, 352): the 256-px native view plus 96 px
 * of slack on each side (sprite widths, activation). The injected hook
 * (tools/dc_apply_widescreen_hooks.py) replaces the two constants with
 * 0x60 + margin and 0x1C0/0x1A0 + 2*margin, which widens BOTH sides by
 * `margin` without moving the window's base. At margin 0 the expressions
 * evaluate to the authentic constants, so the 4:3 path stays bit-identical.
 *
 * The kept object then computes its screen X/Y ($10/$12), sets its visible
 * bit ($00 bit 4) and writes its OAM entry — which is what puts it in the
 * margins.
 *
 * The sprite emitter (the bank $80/$00 function at $F689, an AOT root) is
 * the other half: its X test at $F755 hides every sprite whose 9-bit OAM X is
 * >= 256 with a low byte < 0xF3. The injected hook keeps the right margin
 * (low byte < margin) and the widened left-edge window (low byte >=
 * 0xF3 - margin) instead, so sprites that the authentic frame clips at the
 * screen edge survive in the margins; everything else keeps the authentic
 * $E0 hide. The framework decodes 256..256+extra as positive (right margin)
 * and >= that as the wrapped left margin (PpuDecodeOamX).
 *
 * Gate: the margins are only widened during stage gameplay with widescreen
 * on — a pillarboxed cutscene must not reveal objects the authentic frame
 * hides. SNESRECOMP_WS_OAM=0 disables both halves for A/B captures.
 */

static int DcOamPolicyEnabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *env = getenv("SNESRECOMP_WS_OAM");
        enabled = env && env[0] ? (env[0] != '0') : 1;
    }
    return enabled;
}

/* Diagnostic/performance cap: SNESRECOMP_WS_CULL=<px> limits how far beyond
 * the native view objects keep updating and sprites keep emitting. 0 keeps
 * the authentic cull window (no margin objects); unset uses the live margin.
 * Useful to measure the guest-side cost of the widened object set. */
static int DcCullMarginOverride(void) {
    static int value = -2;
    if (value == -2) {
        const char *env = getenv("SNESRECOMP_WS_CULL");
        value = env && env[0] ? atoi(env) : -1;
        if (value < 0)
            value = -1;
    }
    return value;
}

int DcWsLiveMargin(void) {
    if (!DcOamPolicyEnabled())
        return 0;
    if (!DcDisplay_IsWidescreenEnabled() || !DcDisplay_IsWidescreenActive())
        return 0;
    if (!DcStageGameplay())
        return 0;
    if (g_ws_extra <= 0)
        return 0;
    /* The left-edge window is 13 + margin pixels of a 9-bit OAM position;
     * 0xF3 - margin must stay positive (kPpuExtraLeftRight caps at 272). */
    int m = g_ws_extra > 0xF0 ? 0xF0 : g_ws_extra;
    int cap = DcCullMarginOverride();
    return (cap >= 0 && cap < m) ? cap : m;
}

int DcWsObjectCullMargin(void) { return DcWsLiveMargin(); }
