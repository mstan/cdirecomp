#include "cdi_sha256.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int check(const uint8_t *data, size_t size, const char *expected) {
    uint8_t digest[32];char hex[65];
    cdi_sha256(data,size,digest);
    for (unsigned i=0;i<32;i++) sprintf(hex+i*2,"%02x",digest[i]);
    if (!strcmp(hex,expected)) return 0;
    fprintf(stderr,"SHA256 length %zu: %s != %s\n",size,hex,expected);return 1;
}
int main(void) {
    int failures=check(NULL,0,"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    failures+=check((const uint8_t *)"abc",3,
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    failures+=check((const uint8_t *)"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",56,
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    uint8_t *million=malloc(1000000);
    if (!million) return 1;
    memset(million,'a',1000000);
    failures+=check(million,1000000,
        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    /* Streaming digests must not depend on chunk boundaries. */
    const size_t sizes[]={0,3,55,56,63,64,65,127,128,2352,16383,16384,16385,1000000};
    const size_t chunks[]={1,7,63,64,65,2352,16384};
    for(unsigned i=0;i<sizeof sizes/sizeof sizes[0];i++) {
        uint8_t expected[32];
        cdi_sha256(million,sizes[i],expected);
        for(unsigned c=0;c<sizeof chunks/sizeof chunks[0];c++) {
            CdiSha256 ctx;uint8_t actual[32];
            cdi_sha256_init(&ctx);
            for(size_t offset=0;offset<sizes[i];offset+=chunks[c]) {
                size_t n=sizes[i]-offset<chunks[c] ? sizes[i]-offset : chunks[c];
                cdi_sha256_update(&ctx,million+offset,n);
            }
            cdi_sha256_final(&ctx,actual);
            if(memcmp(expected,actual,32)) {
                fprintf(stderr,"streaming SHA256 length %zu chunk %zu differs\n",sizes[i],chunks[c]);
                failures++;
            }
        }
    }
    const char *path="sha256-test-input.tmp";
    const size_t file_sizes[]={0,3,55,56,63,64,16383,16384,16385,1000000};
    for(unsigned i=0;i<sizeof file_sizes/sizeof file_sizes[0];i++) {
        FILE *file=fopen(path,"wb");
        if(!file){free(million);return 1;}
        if(fwrite(million,1,file_sizes[i],file)!=file_sizes[i])failures++;
        fclose(file);
        uint8_t expected[32],actual[32];
        cdi_sha256(million,file_sizes[i],expected);
        if(!cdi_sha256_file(path,actual) || memcmp(expected,actual,32))failures++;
    }
    remove(path);
    uint8_t absent[32];
    if(cdi_sha256_file(path,absent))failures++;
    free(million);return failures?1:0;
}
