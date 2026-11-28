#include "cdi_launcher_settings.h"
#include <stdio.h>
#include <string.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"settings failed at %d: %s\n",__LINE__,#x);return 1;}}while(0)
int main(void) {
    CdiPlayerConfig config={0},restored={0};RecompLauncherCSettings settings;
    config.window_width=1280;config.fit_to_screen=1;config.fullscreen=1;
    config.linear_filter=1;config.enable_audio=1;config.volume=73;config.skip_launcher=1;
    config.input_source=2;config.gamepad_instance=192;config.enable_mouse=1;
    config.mouse_sensitivity=1.75f;config.mouse_invert_x=1;config.mouse_invert_y=1;
    for(int i=0;i<6;i++){config.key_bind[i]=i+10;config.pad_bind[i]=i+20;}
    for(int i=0;i<3;i++)config.mouse_bind[i]=i+30;
    strcpy(config.gamepad_guid,"persistent-guid");strcpy(config.bios_path,"original.rom");
    cdi_launcher_settings_from_config(&settings,&config);
    CHECK(settings.player_gamepad_instance[0]==192 && settings.audio_freq==44100);
    restored.diagnostics_recording=1;restored.sync_host_on_startup=1;restored.capture_mouse=1;
    strcpy(restored.disc_path,"original.cue");
    cdi_launcher_settings_to_config(&restored,&settings);
    CHECK(restored.window_width==1280 && restored.fit_to_screen && restored.fullscreen);
    CHECK(restored.linear_filter && restored.enable_audio && restored.volume==73 && restored.skip_launcher);
    CHECK(restored.input_source==2 && restored.gamepad_instance==192);
    CHECK(restored.mouse_sensitivity==1.75f && restored.mouse_invert_x && restored.mouse_invert_y);
    CHECK(!memcmp(restored.key_bind,config.key_bind,sizeof config.key_bind));
    CHECK(!memcmp(restored.pad_bind,config.pad_bind,sizeof config.pad_bind));
    CHECK(!memcmp(restored.mouse_bind,config.mouse_bind,sizeof config.mouse_bind));
    CHECK(!strcmp(restored.gamepad_guid,"persistent-guid") && !strcmp(restored.bios_path,"original.rom"));
    CHECK(restored.diagnostics_recording && restored.sync_host_on_startup && restored.capture_mouse);
    CHECK(!strcmp(restored.disc_path,"original.cue"));
    puts("CD-i launcher settings round trip preserves richer and unrelated saved choices");return 0;
}
