#include "cdi_media.h"
#include "disc_parser.h"
#include "cdi_sha256.h"
#include <stdio.h>
#include <string.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"failed at %d: %s\n",__LINE__,#x);return 1;}}while(0)
int main(void) {
    const char *path="cdi-mod-image-fixture.bin";
    uint8_t raw[CDI_RAW_SECTOR_SIZE]={0},body[2340],data[2048];
    FILE *f=fopen(path,"wb");CHECK(f);
    static uint8_t file_bytes[17*CDI_RAW_SECTOR_SIZE];
    static const uint8_t sync[12]={0,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0};
    memcpy(raw,sync,sizeof sync);raw[15]=2;
    for(unsigned i=0;i<17;i++){memset(raw+24,0,2048);if(i==16)memcpy(raw+25,"CD-I ",5);memcpy(file_bytes+i*sizeof raw,raw,sizeof raw);CHECK(fwrite(raw,1,sizeof raw,f)==sizeof raw);}
    CHECK(!fclose(f));cdi_media_init();CHECK(cdi_media_mount(path));
    CHECK(cdi_media_sector_count()==17 && cdi_media_track_mode()==2);
    char hash_before[65],hash_after[65],file_hash[65];uint8_t digest[32];CHECK(cdi_media_original_sha256(hash_before));
    /* Read through recomp-image-core, the identity still equals the BIN file's SHA-256. */
    cdi_sha256(file_bytes,sizeof file_bytes,digest);for(unsigned i=0;i<32;i++)sprintf(file_hash+2*i,"%02x",digest[i]);
    CHECK(!strcmp(hash_before,file_hash));
    uint8_t value=42,read=0;CHECK(cdi_media_mod_write(27,&value,1));
    CHECK(cdi_media_mod_read(27,&read,1) && read==42);
    CHECK(cdi_media_read_sector_body(0,body) && body[15]==42);
    CHECK(cdi_media_read_sector_form1(0,data) && data[3]==42);
    CHECK(cdi_media_original_sha256(hash_after) && !strcmp(hash_before,hash_after));
    f=fopen(path,"rb");CHECK(f);CHECK(fseek(f,27,SEEK_SET)==0 && fgetc(f)==0);fclose(f);
    CHECK(!cdi_media_mod_write(17u*CDI_RAW_SECTOR_SIZE,&value,1));
    cdi_media_eject();CHECK(!cdi_media_mod_read(27,&read,1));
    /* The same disc described by a CUE sheet mounts through the core too. */
    const char *cue="cdi-mod-image-fixture.cue";
    f=fopen(cue,"wb");CHECK(f);
    CHECK(fputs("FILE \"cdi-mod-image-fixture.bin\" BINARY\r\n  TRACK 01 MODE2/2352\r\n    INDEX 01 00:00:00\r\n",f)>=0);
    CHECK(!fclose(f));CHECK(cdi_media_mount(cue));
    char cue_hash[65];CHECK(cdi_media_original_sha256(cue_hash) && !strcmp(cue_hash,file_hash));
    CHECK(cdi_media_read_sector_form1(16,data) && !memcmp(data+1,"CD-I ",5));
    cdi_media_eject();CHECK(!remove(cue));CHECK(!remove(path));
    puts("CD-i raw-image overlay reaches both sector consumers; original image unchanged");return 0;
}
