#pragma once
#include <stddef.h>
#include <stdint.h>

typedef int (*CdiNativeDispatch)(uint32_t base, uint32_t offset);
typedef void (*CdiNativeFunction)(void);
typedef struct { uint32_t offset; CdiNativeFunction function; } CdiNativeEntry;
typedef struct {
    const char *name;
    uint32_t size;
    uint8_t sha256[32];
    int (*has_offset)(uint32_t);
    CdiNativeDispatch dispatch;
    /* Optional direct-call identities for build-selected native jobs. Older
     * generated catalogs leave these zero and retain faithful execution. */
    const CdiNativeEntry *entries;
    size_t entry_count;
    /* Generated instruction spans; zero/absent means conservative full-image
     * guarding for an older catalog. No original image bytes are shipped. */
    unsigned (*instruction_size)(uint32_t offset);
} CdiNativeModule;

extern const CdiNativeModule g_cdi_native_modules[];
extern const size_t g_cdi_native_module_count;

void cdi_native_reset(void);
extern uint64_t g_cdi_native_invalidation_epoch;
CdiNativeFunction cdi_native_find_function(const uint8_t digest[32], uint32_t offset,
                                          const CdiNativeModule **module);
int cdi_native_job_binding(const CdiNativeModule *module, uint32_t caller,
                          uint32_t *base, uint64_t *token);
/* Called AFTER every CPU/DMA RAM write. No guest loader state is replaced. */
void cdi_native_notify_write(uint32_t address, uint32_t size);
int cdi_native_has_address(uint32_t address);
int cdi_native_dispatch(uint32_t address);
/* An instruction safepoint rejects stale code after writes/unload/overlay. */
uint64_t cdi_native_execution_token(uint32_t base, CdiNativeDispatch expected);
int cdi_native_instruction_valid(uint32_t address, CdiNativeDispatch expected, uint64_t token);

typedef struct {
    uint64_t bindings, invalidations, dispatches, identity_rejections;
    uint64_t guarded_writes;
    uint32_t active, compiled;
} CdiNativeState;
void cdi_native_state(CdiNativeState *out);

enum { CDI_NATIVE_BIND=1, CDI_NATIVE_INVALIDATE=2, CDI_NATIVE_REJECT=3 };
typedef struct {
    uint64_t seq,trace_seq,frame,cycles,epoch;
    uint32_t pc,base,size,module;
    uint8_t type;
} CdiNativeEvent;
int cdi_native_events(CdiNativeEvent *out,int capacity,uint64_t from,
                       uint64_t *total,uint64_t *oldest);
/* Uncovered entries retain image identity at execution time, so a reused RAM
 * address can never promote the previous overlay's offset into another image. */
typedef struct {
    uint32_t module,offset,base;
    uint64_t epoch,frame,trace_seq,hits;
} CdiNativeTarget;
void cdi_native_record_target(uint32_t address);
int cdi_native_targets(CdiNativeTarget *out,int capacity,uint32_t from,
                        uint32_t *total,uint64_t *dropped);
