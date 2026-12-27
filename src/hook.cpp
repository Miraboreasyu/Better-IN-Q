#include "hook.h"
#include "mhw_hook/memory.h"

#include <windows.h>
#include <cstdio>

namespace hook {
namespace {

// One arena for the whole DLL (inq + audio_fix share it); far chunks + cave relays
// take over when the rel32 window is crowded by other mods.
mhw_hook::CtxArena& g_arena = mhw_hook::SharedArena();
bool g_initOk = false;

} // namespace

bool InitArena(std::uintptr_t lo, std::uintptr_t hi, std::size_t size)
{
    std::uintptr_t modLo = 0U, modHi = 0U;
    if (mhw_hook::GetModuleBounds(nullptr, modLo, modHi) &&
        lo >= modLo && hi <= modHi) {
        lo = modLo;
        hi = modHi;
    }
    g_initOk = g_arena.Init(lo, hi, size);
    return g_initOk;
}

bool SealArena()
{
    return g_arena.SealExecuteRead();
}

std::uintptr_t ArenaBase()
{
    return g_initOk ? g_arena.Base() : 0U;
}

std::uintptr_t Commit(const Emitter& e)
{
    return g_arena.Commit(e);
}

bool WriteMem(std::uintptr_t addr, const void* bytes, std::size_t n)
{
    return mhw_hook::WriteCodeBytes(addr, bytes, n);
}

bool PatchJump(std::uintptr_t site, std::size_t len, std::uintptr_t stub)
{
    return g_arena.PatchJump(site, len, stub);
}

bool InstallCtxHook(std::uintptr_t site, std::size_t len, Handler h,
                    const std::uint8_t* displaced, std::size_t dlen)
{
    return g_arena.InstallCtxHook(site, len, h, displaced, dlen);
}

bool InstallCallGate(std::uintptr_t site, volatile std::int32_t* flag,
                     std::int32_t skipWhen, std::int32_t setOnSkip,
                     volatile std::int32_t* enabled, volatile std::int32_t* inflight)
{
    return g_arena.InstallCallGate(site, flag, skipWhen, setOnSkip, enabled, inflight);
}

std::vector<std::uintptr_t> FindAll(std::uintptr_t begin, std::size_t len, const char* pattern)
{
    return mhw_hook::FindPatternAll(begin, len, pattern);
}

int ReplaceModulePointers(std::uintptr_t base, void* oldPtr, void* newPtr, const void* skipLo, const void* skipHi,
                          std::string* where)
{
    if (!base || !oldPtr || !newPtr) return 0;
    MEMORY_BASIC_INFORMATION hdrMbi{};
    if (!::VirtualQuery(reinterpret_cast<LPCVOID>(base), &hdrMbi, sizeof(hdrMbi)) ||
        hdrMbi.State != MEM_COMMIT || (hdrMbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<std::uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    int n = 0;
    for (WORD k = 0; k < nt->FileHeader.NumberOfSections; ++k) {
        if (sec[k].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        const std::uintptr_t secStart = base + sec[k].VirtualAddress;
        const std::size_t secLen = sec[k].Misc.VirtualSize & ~std::size_t(7);
        const std::uintptr_t secEnd = secStart + secLen;
        for (std::uintptr_t cur = secStart; cur < secEnd;) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!::VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) || mbi.RegionSize == 0) {
                break;
            }
            const std::uintptr_t regEnd = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            const std::uintptr_t chunkEnd = (regEnd < secEnd) ? regEnd : secEnd;
            const bool canRead = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
            if (canRead && chunkEnd > cur) {
                const std::uintptr_t alignedEnd = cur + ((chunkEnd - cur) & ~std::size_t(7));
                for (std::uintptr_t addr = cur; addr < alignedEnd; addr += 8) {
                    void** slot = reinterpret_cast<void**>(addr);
                    if (*slot != oldPtr) continue;
                    if (skipLo && reinterpret_cast<const void*>(slot) >= skipLo && reinterpret_cast<const void*>(slot) < skipHi)
                        continue;
                    DWORD oldProt = 0;
                    if (!::VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) continue;
                    ::InterlockedExchangePointer(slot, newPtr);
                    DWORD unused = 0;
                    ::VirtualProtect(slot, sizeof(void*), oldProt, &unused);
                    if (where) {
                        char buf[32];
                        std::snprintf(buf, sizeof(buf), "%.8s+%zx ", reinterpret_cast<const char*>(sec[k].Name),
                                      static_cast<std::size_t>(addr - secStart));
                        *where += buf;
                    }
                    ++n;
                }
            }
            cur = (chunkEnd > cur) ? chunkEnd : secEnd;
        }
    }
    return n;
}

bool TextRange(std::uintptr_t moduleBase, std::uintptr_t& begin, std::size_t& len)
{
    return mhw_hook::GetTextSectionRange(moduleBase, begin, len);
}

} // namespace hook
