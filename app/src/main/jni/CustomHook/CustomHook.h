/* Custom arm64 inline hook engine - public interface. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CHOOK_OK               =  0,
    CHOOK_ERR_INVALID      = -1, /* NULL target/replacement or bad arguments */
    CHOOK_ERR_ALREADY      = -2, /* target already hooked by this engine */
    CHOOK_ERR_NOMEM        = -3, /* mmap failed */
    CHOOK_ERR_PROTECT      = -4, /* mprotect failed */
    CHOOK_ERR_PATCH        = -5, /* entry patch could not be written */
    CHOOK_ERR_NOT_FOUND    = -6, /* remove: target is not in the table */
    CHOOK_ERR_UNSAFE       = -7, /* prologue cannot be relocated safely */
    CHOOK_ERR_SYMBOL       = -8, /* dlopen/dlsym failed */
    CHOOK_ERR_UNSUPPORTED  = -9  /* not arm64-v8a */
} CHookResult;

typedef void (*CHookLogCallback)(const char *message, void *user);

/*
 * Optional diagnostics. Pass NULL to disable. The callback must be
 * async-signal-free (it is called with the hook table mutex held).
 */
void CHookSetLogger(CHookLogCallback callback, void *user);

/*
 * Installs an inline hook at `symbol`, redirecting it to `replace`.
 * On CHOOK_OK, `*result` (when non-NULL) is a callable trampoline that runs the
 * original prologue and then continues the original function.
 *
 * The trampoline keeps the target's signature: cast it to the matching
 * function-pointer type before calling it.
 *
 * Returns CHOOK_ERR_ALREADY if the target is already hooked; in that case
 * `*result` is set to the existing trampoline.
 */
int CHookFunction(void *symbol, void *replace, void **result);

/*
 * Restores the original entry bytes for a hook installed by CHookFunction.
 * The trampoline page is retired, not unmapped, so calls already in flight can
 * finish safely (one page is retained per successful removal).
 */
int CHookRemove(void *symbol);

/*
 * Resolves `symbolName` in `library` (preferring an already-loaded handle and
 * loading it if needed) and hooks it. The dlopen handle is intentionally kept
 * open for the process lifetime so the resolved address stays valid.
 */
int CHookSymbol(const char *library, const char *symbolName,
                void *replace, void **result);

/*
 * Installs a hook on an internal probe, verifies redirect/original/restore, and
 * removes it. Returns CHOOK_OK if the engine works on this device.
 * Safe to call once at startup; do not call concurrently with other hooks.
 */
int CHookSelfTest(void);

#ifdef __cplusplus
}
#endif
