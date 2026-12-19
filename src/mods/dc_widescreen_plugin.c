/*
 * Beavis and Butt-Head widescreen mod plugin.
 *
 * The package (mods/preloaded/packages/beavisandbutthead.enhancement.widescreen)
 * declares the feature "widescreen" with the "aspect" choice; this file is
 * the trusted activation half. The runtime runs the reset callback before
 * activating plugins, so a disabled feature restores authentic 4:3 on every
 * launch even if a legacy config.ini stored Widescreen = 1.
 *
 * Mirrors MegaManXSNESRecomp's src/mods/mmx_widescreen_plugin.c.
 */

#include "mod_runtime.h"

#include <string.h>

#include "dc_display.h"
#include "dc_widescreen.h"

#if defined(RECOMP_LAUNCHER)
#include "recomp_launcher.h"
#endif

/* Must match the manifest: [[target]] applies to the package id, [[feature]]
 * and [[plugin]] carry these ids. */
#define DC_WIDESCREEN_PACKAGE "beavisandbutthead.enhancement.widescreen"
#define DC_WIDESCREEN_FEATURE "widescreen"
#define DC_WIDESCREEN_PLUGIN  "beavisandbutthead.widescreen"

static void DcWidescreenResetMod(void) {
    DcWidescreenReset();
    DcDisplay_SetWidescreenEnabled(false);
}

static void DcWidescreenActivateMod(void) {
    DcRenderAspect aspect = DC_ASPECT_ADAPTIVE;

#if defined(RECOMP_LAUNCHER)
    const RecompLauncherCModProvider *provider =
        snes_mod_runtime_launcher_provider_c();
    RecompLauncherCModOption option;
    for (int i = 0; provider && provider->feature_option_get &&
                    provider->feature_option_get(provider->ctx,
                                                 DC_WIDESCREEN_PACKAGE,
                                                 DC_WIDESCREEN_FEATURE, i,
                                                 &option);
         ++i) {
        if (strcmp(option.id, "aspect") != 0)
            continue;
        if (strcmp(option.value, "16:9") == 0)
            aspect = DC_ASPECT_16_9;
        else if (strcmp(option.value, "21:9") == 0)
            aspect = DC_ASPECT_21_9;
        else if (strcmp(option.value, "32:9") == 0)
            aspect = DC_ASPECT_32_9;
        else if (strcmp(option.value, "16:10") == 0)
            aspect = DC_ASPECT_16_10;
        else if (strcmp(option.value, "48:9") == 0)
            aspect = DC_ASPECT_48_9;
        else
            aspect = DC_ASPECT_ADAPTIVE;
    }
#endif

    DcWidescreenReset();
    g_dc_aspect = aspect;
    DcDisplay_SetWidescreenEnabled(true);
}

SNES_MOD_CONSTRUCTOR(DcRegisterWidescreenPlugin) {
    (void)snes_mod_register_reset_callback(DcWidescreenResetMod);
    (void)snes_mod_register_activation_plugin(DC_WIDESCREEN_PLUGIN,
                                              DcWidescreenActivateMod);
}

/* ---- The Widescreen setting as one row (in-game Options > Video and the
 * launcher's Settings > Video): 0 = Off, 1 = 16:10, 2 = 16:9, 3 = 21:9,
 * 4 = 32:9, 5 = 48:9. First run: 16:9 (dc_options.c). */
int DcWidescreenSetting_Get(void) {
    if (!DcDisplay_IsWidescreenEnabled()) return 0;
    switch (g_dc_aspect) {
    case DC_ASPECT_16_10: return 1;
    case DC_ASPECT_21_9: return 3;
    case DC_ASPECT_32_9: return 4;
    case DC_ASPECT_48_9: return 5;
    default: return 2;
    }
}

int DcWidescreenSetting_Set(int index) {
    if (index < 0 || index > 5) return 0;
    if (index == 0) {
        DcWidescreenResetMod();
        return 1;
    }
    DcWidescreenReset();
    static const DcRenderAspect kByIndex[] = {DC_ASPECT_16_9, DC_ASPECT_16_10, DC_ASPECT_16_9,
                                              DC_ASPECT_21_9, DC_ASPECT_32_9, DC_ASPECT_48_9};
    g_dc_aspect = kByIndex[index];
    DcDisplay_SetWidescreenEnabled(true);
    return 1;
}

/* dc_options.ini spelling of a setting index, and back. */
const char *DcWidescreenSetting_Name(int index) {
    static const char *const k[] = {"off", "16:10", "16:9", "21:9", "32:9", "48:9"};
    return index >= 0 && index <= 5 ? k[index] : "off";
}
int DcWidescreenSetting_Parse(const char *v) {
    if (!v) return 0;
    if (!strcmp(v, "48:9")) return 5;
    if (!strcmp(v, "32:9")) return 4;
    if (!strcmp(v, "21:9")) return 3;
    if (!strcmp(v, "16:9") || !strcmp(v, "on") || !strcmp(v, "1")) return 2;
    if (!strcmp(v, "16:10")) return 1;
    return 0;
}
