#pragma once
#include "recomp_mod.h"
/* Bind once at boot to the original read-only firmware or disc SHA-256.
 * image/cartridge address the loaded BIOS for no-disc sessions, or the disc
 * overlay for disc sessions; bios and disc remain explicit address spaces.
 * RAM, loaded BIOS and optional disc overlays are writable only through plans.
 * Call on the paused machine owner thread, before installing any mod hooks. */
int cdi_mod_begin_session(const char *game_id,const char *source_sha256,int disc_backed);
/* The caller owns a resolved, identity-bound plan. Apply only on the machine
 * owner thread at an instruction/field boundary, with execution paused. */
int cdi_mod_apply(rmod_context *,const rmod_patch *,size_t,const rmod_hook *,size_t,uint8_t plan_identity[32]);
/* Trusted host callbacks; a committed frame hook executes on the owner thread. */
int cdi_mod_register_hook(const char *id,void (*callback)(void));
void cdi_mod_frame(void);
/* Install/remove one trusted built-in feature through the same identity-bound
 * transaction as imported plans. Hook removal uses the "disable." action. */
int cdi_mod_set_builtin_hook(const char *id,int enabled,uint8_t plan_identity[32]);
