/* Copyright 2026 Matthew Stan. SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 * Optional CD-i diagnostics UI provider, extracted from HotelMarioRecomp. */
#pragma once
#include "player_config.h"
#include <string.h>
#include "recomp_launcher.h"
static int diagnostics_feature_count(void *ctx){(void)ctx;return 1;}
static int diagnostics_feature_get(void *ctx,int index,RecompLauncherCModFeature *out) {
    if(index)return 0;CdiPlayerConfig *config=ctx;memset(out,0,sizeof *out);
    strcpy(out->id,"input-recording");strcpy(out->package_id,"cdi.diagnostics");strcpy(out->package_version,"1.0.0");strcpy(out->package_name,"Gameplay Diagnostics");strcpy(out->name,"Gameplay Diagnostics");
    strcpy(out->description,"Record controller input and frame numbers for gameplay diagnostics. This choice is remembered independently of display settings.");
    strcpy(out->group,"Diagnostics");out->enabled=config->diagnostics_recording;return 1;
}
static int diagnostics_feature_enable(void *ctx,const char *package,const char *feature,int enabled) {
    if(strcmp(package,"cdi.diagnostics") || strcmp(feature,"input-recording"))return 0;
    ((CdiPlayerConfig*)ctx)->diagnostics_recording=!!enabled;return 1;
}
static int diagnostics_mod_commit(void *ctx,const char *image){(void)ctx;(void)image;return 1;}
/* The feature surface is a complete callback group, even for a feature with
 * zero options. Absent callbacks select the UI's package-only fallback. */
static int diagnostics_feature_option_get(void *ctx,const char *package,const char *feature,
                                           int index,RecompLauncherCModOption *out) {
    (void)ctx;(void)package;(void)feature;(void)index;(void)out;return 0;
}
static int diagnostics_feature_choice_get(void *ctx,const char *package,const char *feature,
                                           const char *option,int index,RecompLauncherCModChoice *out) {
    (void)ctx;(void)package;(void)feature;(void)option;(void)index;(void)out;return 0;
}
static int diagnostics_feature_set_option(void *ctx,const char *package,const char *feature,
                                           const char *option,const char *value) {
    (void)ctx;(void)package;(void)feature;(void)option;(void)value;return 0;
}
static void cdi_launcher_diagnostics_init(RecompLauncherCModProvider *provider,CdiPlayerConfig *config) {
    memset(provider,0,sizeof *provider);provider->ctx=config;
    provider->feature_count=diagnostics_feature_count;
    provider->feature_get=diagnostics_feature_get;
    provider->feature_option_get=diagnostics_feature_option_get;
    provider->feature_choice_get=diagnostics_feature_choice_get;
    provider->feature_enable=diagnostics_feature_enable;
    provider->feature_set_option=diagnostics_feature_set_option;
    provider->commit=diagnostics_mod_commit;
}
