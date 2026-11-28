#include "cdi_runtime.h"
#include "cdi_mod.h"
#include "cdi_diagnostics.h"
#include <stdio.h>
#include <string.h>
uint8_t g_ram0[CDI_RAM0_SIZE],g_ram1[CDI_RAM1_SIZE],g_rom[CDI_ROM_SIZE];
uint64_t g_frame_count=1;
void cdi_native_notify_write(uint32_t a,uint32_t n){(void)a;(void)n;}
int cdi_media_mod_read(uint64_t a,void *b,size_t n){(void)a;(void)b;(void)n;return 0;}
int cdi_media_mod_write(uint64_t a,const void *b,size_t n){(void)a;(void)b;(void)n;return 0;}
uint32_t cdi_input_get(void){return 3;}
void cdi_input_pending_relative(int *x,int *y){*x=0;*y=0;}
int cdi_player_config_sibling_path(const char *profile,const char *name,char *out,size_t size) {
    const char *slash=strrchr(profile,'/');
    return slash && snprintf(out,size,"%.*s/%s",(int)(slash-profile),profile,name)<(int)size;
}
int main(int argc,char **argv) {
    if(argc!=2)return 1;
    const char *sha="1234567890abcdef1234567890abcdef1234567890abcdef1234567890abcdef";
    if(!cdi_mod_begin_session("cdi.menu",sha,0))return 2;
    cdi_diagnostics_begin(0,argv[1]);
    cdi_diagnostics_begin(1,argv[1]);cdi_mod_frame();
    char path[1024];
    if(!cdi_player_config_sibling_path(argv[1],"diagnostics-input.log",path,sizeof path))return 3;
    /* Writer flush/close is its normal atexit lifecycle, verified by wrapper. */
    puts("firmware-only diagnostics registered and recorded without a disc");return 0;
}
