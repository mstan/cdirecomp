/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 * CD-i settings transfer, extracted from the Hotel Mario launcher. */
#include "cdi_launcher_settings.h"
#include <stdio.h>
#include <string.h>
void cdi_launcher_settings_from_config(RecompLauncherCSettings *s,const CdiPlayerConfig *c) {
    memset(s,0,sizeof *s);
    s->window_scale=2;s->window_width=c->window_width;s->aspect_index=c->fit_to_screen;
    s->fullscreen=c->fullscreen;s->linear_filter=c->linear_filter;
    s->enable_audio=c->enable_audio;s->audio_freq=44100;s->volume=c->volume;
    s->skip_launcher=c->skip_launcher;s->player_src[0]=c->input_source;
    /* The selected live device is transient; its GUID alone is persistent. */
    s->player_gamepad_instance[0]=c->gamepad_instance;
    s->mouse_enabled=c->enable_mouse;s->mouse_sensitivity=c->mouse_sensitivity;
    s->mouse_invert_x=c->mouse_invert_x;s->mouse_invert_y=c->mouse_invert_y;
    memcpy(s->mouse_bind,c->mouse_bind,sizeof c->mouse_bind);
    memcpy(s->player_key_bind[0],c->key_bind,sizeof c->key_bind);
    memcpy(s->player_pad_bind[0],c->pad_bind,sizeof c->pad_bind);
    snprintf(s->player_gamepad_guid[0],sizeof s->player_gamepad_guid[0],"%s",c->gamepad_guid);
    snprintf(s->bios_path,sizeof s->bios_path,"%s",c->bios_path);
}
void cdi_launcher_settings_to_config(CdiPlayerConfig *c,const RecompLauncherCSettings *s) {
    c->window_width=s->window_width;c->fit_to_screen=s->aspect_index==1;
    c->fullscreen=s->fullscreen;c->linear_filter=s->linear_filter;
    c->enable_audio=s->enable_audio;c->volume=s->volume;c->skip_launcher=s->skip_launcher;
    c->input_source=s->player_src[0];c->gamepad_instance=s->player_gamepad_instance[0];
    c->enable_mouse=s->mouse_enabled;c->mouse_sensitivity=s->mouse_sensitivity;
    c->mouse_invert_x=s->mouse_invert_x;c->mouse_invert_y=s->mouse_invert_y;
    memcpy(c->mouse_bind,s->mouse_bind,sizeof c->mouse_bind);
    memcpy(c->key_bind,s->player_key_bind[0],sizeof c->key_bind);
    memcpy(c->pad_bind,s->player_pad_bind[0],sizeof c->pad_bind);
    snprintf(c->gamepad_guid,sizeof c->gamepad_guid,"%s",s->player_gamepad_guid[0]);
    snprintf(c->bios_path,sizeof c->bios_path,"%s",s->bios_path);
    /* Leave native save/clock, diagnostics and title disc choices untouched. */
}
