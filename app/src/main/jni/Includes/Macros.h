#ifndef ANDROID_MOD_MENU_MACROS_H
#define ANDROID_MOD_MENU_MACROS_H

#include <dlfcn.h>
#include <algorithm>
#include <string>
#include <vector>

#include "obfuscate.h"
#include "Utils.h"
#include "KittyMemory/MemoryPatch.h"
#include <CustomHook/CustomHook.h>

// Library targeted by the HOOK()/PATCH() convenience macros.
// Change this if you are hooking a different library by default.
inline const char *targetLibName = "libil2cpp.so";

// Thin wrapper so the HOOK* macros below stay readable and share one call site.
// Uses the custom engine (per-hook W^X pages, 4-byte relative entry branch).
// Returns a CHookResult value; existing call sites can ignore it.
inline int hook(void *offset, void *ptr, void **orig) {
#if defined(__aarch64__)
    return CHookFunction(offset, ptr, orig);
#else
    (void) offset;
    (void) ptr;
    (void) orig;
    return CHOOK_ERR_UNSUPPORTED;
#endif
}

// Inline hook macros (arm64-v8a) using the custom CHookFunction engine.
#define HOOK(offset, ptr, orig) hook((void *)getAbsoluteAddress(targetLibName, string2Offset(offset)), (void *)ptr, (void **)&orig)
#define HOOK_LIB(lib, offset, ptr, orig) hook((void *)getAbsoluteAddress(lib, string2Offset(offset)), (void *)ptr, (void **)&orig)

#define HOOK_NO_ORIG(offset, ptr) hook((void *)getAbsoluteAddress(targetLibName, string2Offset(offset)), (void *)ptr, NULL)
#define HOOK_LIB_NO_ORIG(lib, offset, ptr) hook((void *)getAbsoluteAddress(lib, string2Offset(offset)), (void *)ptr, NULL)

// Symbol-based hooks go through CHookSymbol, which keeps the dlopen handle
// alive for the process lifetime and reports resolution failures instead of
// racing a NULL target into CHookFunction.
inline int hookSymbol(const char *lib, const char *sym, void *ptr, void **orig) {
    if (lib == nullptr || sym == nullptr || ptr == nullptr) return CHOOK_ERR_INVALID;
    return CHookSymbol(lib, sym, ptr, orig);
}

#define HOOKSYM(sym, ptr, org) hookSymbol(targetLibName, sym, (void *)ptr, (void **)&org)
#define HOOKSYM_LIB(lib, sym, ptr, org) hookSymbol(lib, sym, (void *)ptr, (void **)&org)

#define HOOKSYM_NO_ORIG(sym, ptr) hookSymbol(targetLibName, sym, (void *)ptr, NULL)
#define HOOKSYM_LIB_NO_ORIG(lib, sym, ptr) hookSymbol(lib, sym, (void *)ptr, NULL)

// Restore a hook installed by the macros above.
#define UNHOOK(offset) CHookRemove((void *)getAbsoluteAddress(targetLibName, string2Offset(offset)))
#define UNHOOK_LIB(lib, offset) CHookRemove((void *)getAbsoluteAddress(lib, string2Offset(offset)))
#define UNHOOK_ADDR(addr) CHookRemove((void *)(addr))

// One MemoryPatch per (library, offset/address) so the original bytes survive toggling on/off.
struct PatchEntry {
    std::string lib;
    uint64_t key;
    MemoryPatch patch;
};

inline std::vector<PatchEntry> memoryPatches;

inline PatchEntry *findPatchEntry(const std::string &libName, uint64_t key) {
    for (size_t i = 0; i < memoryPatches.size(); i++) {
        if (memoryPatches[i].key == key && memoryPatches[i].lib == libName) {
            return &memoryPatches[i];
        }
    }
    return nullptr;
}

inline void togglePatchEntry(PatchEntry *entry, uint64_t key, bool isOn) {
    if (entry == nullptr || !entry->patch.isValid()) {
        LOGE("Failing offset: 0x%llX, please re-check the hex", (unsigned long long)key);
        return;
    }
    if (isOn) {
        if (!entry->patch.Modify()) {
            LOGE("Something went wrong while patching this offset: 0x%llX",
                 (unsigned long long)key);
        }
    } else {
        if (!entry->patch.Restore()) {
            LOGE("Something went wrong while restoring this offset: 0x%llX",
                 (unsigned long long)key);
        }
    }
}

inline void patchOffset(const char *fileName, uint64_t offset, std::string hexBytes, bool isOn) {
    std::string libName = fileName ? fileName : "";
    PatchEntry *entry = findPatchEntry(libName, offset);
    if (entry == nullptr) {
        memoryPatches.push_back(PatchEntry{
                libName, offset, MemoryPatch::createWithHex(fileName, offset, hexBytes)});
        entry = &memoryPatches.back();
    }
    togglePatchEntry(entry, offset, isOn);
}

inline void patchOffsetSym(uintptr_t absolute_address, std::string hexBytes, bool isOn) {
    if (absolute_address == 0) {
        LOGE("Failing symbol address: 0x0");
        return;
    }
    PatchEntry *entry = findPatchEntry("", (uint64_t)absolute_address);
    if (entry == nullptr) {
        memoryPatches.push_back(PatchEntry{
                "", (uint64_t)absolute_address, MemoryPatch::createWithHex(absolute_address, hexBytes)});
        entry = &memoryPatches.back();
    }
    togglePatchEntry(entry, (uint64_t)absolute_address, isOn);
}

inline uintptr_t findSymbolAddress(const char *lib, const char *sym) {
    if (lib == nullptr || sym == nullptr)
        return 0;
    void *handle = dlopen(lib, RTLD_NOLOAD);
    if (handle == nullptr)
        return 0;
    uintptr_t addr = (uintptr_t)dlsym(handle, sym);
    dlclose(handle);
    return addr;
}

#define PATCH(offset, hex) patchOffset(targetLibName, string2Offset(offset), hex, true)
#define PATCH_LIB(lib, offset, hex) patchOffset(lib, string2Offset(offset), hex, true)

#define PATCH_SYM(sym, hex) patchOffsetSym(findSymbolAddress(targetLibName, sym), hex, true)
#define PATCH_LIB_SYM(lib, sym, hex) patchOffsetSym(findSymbolAddress(lib, sym), hex, true)

#define PATCH_SWITCH(offset, hex, boolean) patchOffset(targetLibName, string2Offset(offset), hex, boolean)
#define PATCH_LIB_SWITCH(lib, offset, hex, boolean) patchOffset(lib, string2Offset(offset), hex, boolean)

#define PATCH_SYM_SWITCH(sym, hex, boolean) patchOffsetSym(findSymbolAddress(targetLibName, sym), hex, boolean)
#define PATCH_LIB_SYM_SWITCH(lib, sym, hex, boolean) patchOffsetSym(findSymbolAddress(lib, sym), hex, boolean)

#define RESTORE(offset) patchOffset(targetLibName, string2Offset(offset), "", false)
#define RESTORE_LIB(lib, offset) patchOffset(lib, string2Offset(offset), "", false)

#define RESTORE_SYM(sym) patchOffsetSym(findSymbolAddress(targetLibName, sym), "", false)
#define RESTORE_LIB_SYM(lib, sym) patchOffsetSym(findSymbolAddress(lib, sym), "", false)

#endif // ANDROID_MOD_MENU_MACROS_H
