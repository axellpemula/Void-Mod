//
//  KittyMemory.cpp
//
//  Created by MJ (Ruit) on 1/1/19.
//

#include <fcntl.h>
#include <elf.h>
#include <string.h>

#include <Includes/obfuscate.h>
#include "KittyMemory.h"

using KittyMemory::Memory_Status;
using KittyMemory::ProcMap;


struct mapsCache {
    std::string identifier;
    ProcMap map;
};

static std::vector<mapsCache> __mapsCache;
static ProcMap findMapInCache(std::string id){
    ProcMap ret;
    for(int i = 0; i < __mapsCache.size(); i++){
        if(__mapsCache[i].identifier.compare(id) == 0){
            ret = __mapsCache[i].map;
            break;
        }
    }
    return ret;
}


bool KittyMemory::ProtectAddr(void *addr, size_t length, int protection) {
   uintptr_t pageStart = _PAGE_START_OF_(addr);
   uintptr_t pageLen   = _PAGE_LEN_OF_(addr, length);
   return (
     mprotect(reinterpret_cast<void *>(pageStart), pageLen, protection) != -1
 );
}


Memory_Status KittyMemory::memWrite(void *addr, const void *buffer, size_t len) {
    if (addr == NULL)
        return INV_ADDR;

    if (buffer == NULL)
        return INV_BUF;

    if (len < 1 || len > INT_MAX)
        return INV_LEN;

    if (!ProtectAddr(addr, len, _PROT_RWX_))
        return INV_PROT;

    if (memcpy(addr, buffer, len) != NULL && ProtectAddr(addr, len, _PROT_RX_))
        return SUCCESS;

    return FAILED;
}


Memory_Status KittyMemory::memRead(void *buffer, const void *addr, size_t len) {
    if (addr == NULL)
        return INV_ADDR;

    if (buffer == NULL)
        return INV_BUF;

    if (len < 1 || len > INT_MAX)
        return INV_LEN;

    if (memcpy(buffer, addr, len) != NULL)
        return SUCCESS;

    return FAILED;
}


std::string KittyMemory::read2HexStr(const void *addr, size_t len) {
    char temp[len];
    memset(temp, 0, len);

    const size_t bufferLen = len * 2 + 1;
    char buffer[bufferLen];
    memset(buffer, 0, bufferLen);

    std::string ret;

    if (memRead(temp, addr, len) != SUCCESS)
        return ret;

    for (int i = 0; i < len; i++) {
        sprintf(&buffer[i * 2], "%02X", (unsigned char) temp[i]);
    }

    ret += buffer;
    return ret;
}

// ---------------------------------------------------------------------------
// /proc/self/maps parsing
//
// Some games map the same library more than once (for example a plain
// read-only map of the whole file for integrity checks next to the real
// loaded module). The old implementation returned the first line that
// matched the library name, which can be that decoy mapping, so patches
// were written into a copy that never executes. We now locate the real
// module by using the executable PT_LOAD segment as the anchor.
// ---------------------------------------------------------------------------

struct MapsRegion {
    uintptr_t start;
    uintptr_t end;
    uintptr_t offset;
    std::string perms;
    std::string path;
};

static std::vector<MapsRegion> readMapsRegions() {
    std::vector<MapsRegion> regions;

    FILE *fp = fopen("/proc/self/maps", "rt");
    if (fp == NULL)
        return regions;

    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        unsigned long long start = 0, end = 0;
        char perms[8] = {0};
        unsigned long offset = 0;
        int nameStart = 0;

        if (sscanf(line, "%llx-%llx %7s %lx %*s %*d %n",
                   &start, &end, perms, &offset, &nameStart) < 4)
            continue;

        MapsRegion region;
        region.start  = (uintptr_t) start;
        region.end    = (uintptr_t) end;
        region.offset = (uintptr_t) offset;
        region.perms  = perms;

        if (nameStart > 0 && nameStart < (int) sizeof(line)) {
            std::string name = line + nameStart;
            while (!name.empty() &&
                   (name[name.size() - 1] == '\n' || name[name.size() - 1] == '\r'))
                name.erase(name.size() - 1);
            region.path = name;
        }

        regions.push_back(region);
    }

    fclose(fp);
    return regions;
}

struct ElfLoadSegment {
    uintptr_t offset;
    uintptr_t vaddr;
    bool executable;
};

static bool readElfLoadSegments(const char *path, std::vector<ElfLoadSegment> &out) {
    if (path == NULL || path[0] == '\0')
        return false;

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;

    Elf64_Ehdr ehdr;
    if (pread(fd, &ehdr, sizeof(ehdr), 0) != (ssize_t) sizeof(ehdr) ||
        memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr.e_phentsize != sizeof(Elf64_Phdr)) {
        close(fd);
        return false;
    }

    for (int i = 0; i < (int) ehdr.e_phnum; i++) {
        Elf64_Phdr phdr;
        off_t phdrOffset = (off_t) ehdr.e_phoff + (off_t) i * (off_t) sizeof(phdr);
        if (pread(fd, &phdr, sizeof(phdr), phdrOffset) != (ssize_t) sizeof(phdr))
            break;
        if (phdr.p_type != PT_LOAD)
            continue;

        ElfLoadSegment segment;
        segment.offset     = (uintptr_t) phdr.p_offset;
        segment.vaddr      = (uintptr_t) phdr.p_vaddr;
        segment.executable = (phdr.p_flags & PF_X) != 0;
        out.push_back(segment);
    }

    close(fd);
    return !out.empty();
}

/*
 * Returns the load bias (address of virtual address 0) of the loaded module,
 * skipping read-only decoy copies of the same file.
 */
static uintptr_t findModuleBase(const char *libraryName) {
    if (libraryName == NULL || libraryName[0] == '\0')
        return 0;

    std::vector<MapsRegion> regions = readMapsRegions();
    if (regions.empty())
        return 0;

    std::string libPath;
    for (size_t i = 0; i < regions.size(); i++) {
        if (!regions[i].path.empty() &&
            regions[i].path.find(libraryName) != std::string::npos) {
            libPath = regions[i].path;
            break;
        }
    }
    if (libPath.empty())
        return 0;

    // Preferred: derive the bias from an executable PT_LOAD segment.
    std::vector<ElfLoadSegment> loads;
    if (readElfLoadSegments(libPath.c_str(), loads)) {
        const uintptr_t pageMask = (uintptr_t) _SYS_PAGE_SIZE_ - 1;

        for (size_t s = 0; s < loads.size(); s++) {
            if (!loads[s].executable)
                continue;

            uintptr_t filePage  = loads[s].offset & ~pageMask;
            uintptr_t vaddrPage = loads[s].vaddr - (loads[s].offset - filePage);

            for (size_t i = 0; i < regions.size(); i++) {
                const MapsRegion &region = regions[i];
                if (region.path != libPath || region.offset != filePage)
                    continue;
                if (region.perms.find('x') == std::string::npos)
                    continue;

                uintptr_t base = region.start - vaddrPage;
                if (base == 0)
                    continue;

                // The module must also expose a file-offset-0 mapping at base.
                for (size_t j = 0; j < regions.size(); j++) {
                    if (regions[j].path == libPath && regions[j].offset == 0 &&
                        regions[j].start == base)
                        return base;
                }
            }
        }
    }

    // Fallback: file-offset-0 region that is followed by the largest
    // executable region belonging to the same file.
    uintptr_t bestBase = 0;
    uintptr_t bestExec = 0;
    for (size_t i = 0; i < regions.size(); i++) {
        if (regions[i].path != libPath || regions[i].offset != 0)
            continue;

        uintptr_t execSize = 0;
        for (size_t j = i + 1; j < regions.size(); j++) {
            if (regions[j].path != libPath)
                continue;
            if (regions[j].start - regions[i].start > (uintptr_t) (1 << 30))
                break;
            if (regions[j].perms.find('x') != std::string::npos)
                execSize += regions[j].end - regions[j].start;
        }

        if (execSize > bestExec) {
            bestExec = execSize;
            bestBase = regions[i].start;
        }
    }
    if (bestBase != 0)
        return bestBase;

    // Last resort: first file-offset-0 mapping (legacy behaviour).
    for (size_t i = 0; i < regions.size(); i++) {
        if (regions[i].path == libPath && regions[i].offset == 0)
            return regions[i].start;
    }

    return 0;
}

ProcMap KittyMemory::getLibraryMap(const char *libraryName) {
    ProcMap retMap;

    uintptr_t base = findModuleBase(libraryName);
    if (base == 0)
        return retMap;

    retMap.startAddr = reinterpret_cast<void *>(base);
    retMap.endAddr   = reinterpret_cast<void *>(base + 1);
    retMap.length    = 1;
    retMap.offset    = 0;
    retMap.perms     = "r-xp";
    retMap.pathname  = libraryName;

    std::vector<MapsRegion> regions = readMapsRegions();
    for (size_t i = 0; i < regions.size(); i++) {
        if (regions[i].start == base && regions[i].offset == 0) {
            retMap.endAddr  = reinterpret_cast<void *>(regions[i].end);
            retMap.length   = regions[i].end - regions[i].start;
            retMap.perms    = regions[i].perms;
            retMap.pathname = regions[i].path;
            break;
        }
    }

    return retMap;
}

uintptr_t KittyMemory::getAbsoluteAddress(const char *libraryName, uintptr_t relativeAddr, bool useCache) {
    ProcMap libMap;

    if(useCache){
        libMap = findMapInCache(libraryName);
        if(libMap.isValid())
        return (reinterpret_cast<uintptr_t>(libMap.startAddr) + relativeAddr);
    }

    libMap = getLibraryMap(libraryName);
    if (!libMap.isValid())
        return 0;

    if(useCache){
        mapsCache cachedMap;
        cachedMap.identifier = libraryName;
        cachedMap.map        = libMap;
        __mapsCache.push_back(cachedMap);
    }

    return (reinterpret_cast<uintptr_t>(libMap.startAddr) + relativeAddr);
}
