#include "audio_fix.h"

#include "game.h"
#include "log.h"
#include "mhw_hook/ctx_hook.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>

namespace audio_fix {
namespace {

using game::EXE;
using game::P;
using game::Rd;
using game::Readable;
using game::SafeCopyRead;

// Verified MHW:I 15.23 addresses:
// - sMhWwiseManager::triggerAreaTransition(this, prevArea, curArea, type)
//   type=0: leave old area (emits STOP_BGM_*); type=1: enter new area (emits PLAY_BGM_* + stage ambience/SFX).
// - uGUICommonSaveLoad::clear28f4: clears +0x28F4 (isLoadingActive) each tick.
// - During short loads (~0.75s, e.g. direct quest reset or warm cache re-entry),
//   uGUICommonSaveLoad's fade-out handler (0x141D8CFC0) can be skipped completely,
//   leaving type=0 unpaired with type=1 and muting BGM + area SFX until the next full load.
constexpr std::uintptr_t kTrigAreaTrans = EXE + 0x1B1E380; // 44 89 4C 24 20 : mov [rsp+0x20], r9d
constexpr std::uintptr_t kLoadClear28f4 = EXE + 0x1D8CFB0; // C6 81 F4 28 00 00 00 : mov byte [rcx+0x28F4], 0
constexpr std::uintptr_t pMhArea        = EXE + 0x51C42B8; // sMhArea::Instance (+0xD324 prev, +0xD328 cur)
constexpr std::uintptr_t pMhWwiseMgr    = EXE + 0x500EA70; // sMhWwiseManager::Instance (+0x6D8 trigger res)

// Native loads fire type=1 within ~2ms after +0x28F4 drops to 0 at quest stage 2.
// Waiting 100ms post-load only fires recovery after the engine has already dropped type=1,
// adding 0ms to reset/blackout timing.
constexpr std::uint64_t kRecoveryIdleMs = 100ULL;

using TriggerAreaTransitionFn = void (*)(std::uintptr_t mgr, std::uint32_t prevArea,
                                         std::uint32_t curArea, std::uint32_t type);

mhw_hook::CtxArena g_arena;
bool g_installed = false;

std::atomic<bool> g_pendingAreaEnter{false};
std::atomic<bool> g_sawActiveSinceType0{false};
std::atomic<bool> g_suppressDupType1{false};
std::atomic<std::uint64_t> g_lastActiveMs{0};
thread_local bool t_inRecovery = false;

bool BytesMatch(std::uintptr_t addr, const std::uint8_t* want, std::size_t n) noexcept
{
    std::uint8_t buf[16]{};
    if (n > sizeof(buf) || !SafeCopyRead(addr, buf, n)) return false;
    return std::memcmp(buf, want, n) == 0;
}

std::uint32_t ReadQuestStage() noexcept
{
    const std::uintptr_t q = P(game::pQuest);
    return (q && Readable(q + 0x38, 4)) ? Rd<std::uint32_t>(q + 0x38) : 0u;
}

std::uint8_t OnAreaTransGate(std::uint64_t /*mgr*/, std::uint64_t prevArea,
                             std::uint64_t curArea, std::uint64_t type64)
{
    if (t_inRecovery) return 0u;

    const std::uint32_t type = static_cast<std::uint32_t>(type64);
    if (type == 0u) {
        g_pendingAreaEnter.store(true, std::memory_order_release);
        g_sawActiveSinceType0.store(false, std::memory_order_release);
        g_suppressDupType1.store(false, std::memory_order_release);
    } else if (type == 1u) {
        if (g_suppressDupType1.exchange(false, std::memory_order_acq_rel)) {
            Log("audio-fix: suppressed late duplicate AREA_TRANS %u->%u type=1",
                static_cast<unsigned>(prevArea), static_cast<unsigned>(curArea));
            return 1u;
        }
        g_pendingAreaEnter.store(false, std::memory_order_release);
    }
    return 0u;
}

void OnLoadClear28f4(std::uint64_t obj)
{
    const std::uint8_t active = (obj && Readable(obj + 0x28F4, 1)) ? Rd<std::uint8_t>(obj + 0x28F4) : 0xFFu;
    const std::uint64_t now = ::GetTickCount64();

    if (active == 1u) {
        g_lastActiveMs.store(now, std::memory_order_relaxed);
        g_sawActiveSinceType0.store(true, std::memory_order_release);
        return;
    }

    if (active != 0u ||
        !g_pendingAreaEnter.load(std::memory_order_acquire) ||
        !g_sawActiveSinceType0.load(std::memory_order_acquire) ||
        ReadQuestStage() != 2u) {
        return;
    }

    const std::uint64_t lastActive = g_lastActiveMs.load(std::memory_order_relaxed);
    if (lastActive == 0 || now < lastActive || (now - lastActive) < kRecoveryIdleMs) return;

    const std::uintptr_t mgr = P(pMhWwiseMgr);
    const std::uintptr_t area = P(pMhArea);
    if (!mgr || !Readable(mgr + 0x6D8, 8) || Rd<std::uint64_t>(mgr + 0x6D8) == 0) return;
    if (!area || !Readable(area + 0xD324, 8)) return;

    if (!g_pendingAreaEnter.exchange(false, std::memory_order_acq_rel)) return;

    const std::uint32_t prevArea = Rd<std::uint32_t>(area + 0xD324);
    const std::uint32_t curArea  = Rd<std::uint32_t>(area + 0xD328);
    g_suppressDupType1.store(true, std::memory_order_release);
    Log("audio-fix: recovered missed AREA_TRANS %u->%u type=1 (idle=%llums)",
        prevArea, curArea, static_cast<unsigned long long>(now - lastActive));

    t_inRecovery = true;
    reinterpret_cast<TriggerAreaTransitionFn>(kTrigAreaTrans)(mgr, prevArea, curArea, 1u);
    t_inRecovery = false;
}

bool InstallAreaTransGate()
{
    static const std::uint8_t kOrig[] = {0x44, 0x89, 0x4C, 0x24, 0x20};
    if (!BytesMatch(kTrigAreaTrans, kOrig, sizeof(kOrig))) {
        Log("audio-fix: skip AreaTransGate (bytes mismatch @ %p)", (void*)kTrigAreaTrans);
        return false;
    }
    mhw_hook::Emitter e;
    // Entry RSP is 8 mod 16; sub 0x48 aligns to 0 mod 16 with shadow space + 4 saved arg slots.
    e.b({0x48, 0x83, 0xEC, 0x48})                   // sub rsp, 0x48
     .b({0x48, 0x89, 0x4C, 0x24, 0x20})             // mov [rsp+0x20], rcx
     .b({0x48, 0x89, 0x54, 0x24, 0x28})             // mov [rsp+0x28], rdx
     .b({0x4C, 0x89, 0x44, 0x24, 0x30})             // mov [rsp+0x30], r8
     .b({0x4C, 0x89, 0x4C, 0x24, 0x38})             // mov [rsp+0x38], r9
     .b({0x48, 0xB8}).u64(reinterpret_cast<std::uint64_t>(&OnAreaTransGate))
     .b({0xFF, 0xD0})                               // call rax
     .b({0x4C, 0x8B, 0x4C, 0x24, 0x38})             // mov r9,  [rsp+0x38]
     .b({0x4C, 0x8B, 0x44, 0x24, 0x30})             // mov r8,  [rsp+0x30]
     .b({0x48, 0x8B, 0x54, 0x24, 0x28})             // mov rdx, [rsp+0x28]
     .b({0x48, 0x8B, 0x4C, 0x24, 0x20})             // mov rcx, [rsp+0x20]
     .b({0x48, 0x83, 0xC4, 0x48})                   // add rsp, 0x48
     .b({0x84, 0xC0})                               // test al, al
     .b({0x74, 0x01})                               // jz do_orig
     .b({0xC3})                                     // ret
     .raw(kOrig, sizeof(kOrig))
     .jmpAbs(kTrigAreaTrans + sizeof(kOrig));
    const std::uintptr_t stub = g_arena.Commit(e);
    return stub != 0 && g_arena.PatchJump(kTrigAreaTrans, sizeof(kOrig), stub);
}

bool InstallLoadClearObserver()
{
    static const std::uint8_t kOrig[] = {0xC6, 0x81, 0xF4, 0x28, 0x00, 0x00, 0x00};
    if (!BytesMatch(kLoadClear28f4, kOrig, sizeof(kOrig))) {
        Log("audio-fix: skip LoadClear28f4 (bytes mismatch @ %p)", (void*)kLoadClear28f4);
        return false;
    }
    mhw_hook::Emitter e;
    // Preserve all volatile GPRs + XMM0..5 (entry RSP is 8 mod 16; sub 0xB8 -> 0 mod 16).
    e.b({0x48, 0x81, 0xEC, 0xB8, 0x00, 0x00, 0x00}) // sub rsp, 0xB8
     .b({0x48, 0x89, 0x4C, 0x24, 0x20})             // mov [rsp+0x20], rcx
     .b({0x48, 0x89, 0x54, 0x24, 0x28})             // mov [rsp+0x28], rdx
     .b({0x4C, 0x89, 0x44, 0x24, 0x30})             // mov [rsp+0x30], r8
     .b({0x4C, 0x89, 0x4C, 0x24, 0x38})             // mov [rsp+0x38], r9
     .b({0x4C, 0x89, 0x54, 0x24, 0x40})             // mov [rsp+0x40], r10
     .b({0x4C, 0x89, 0x5C, 0x24, 0x48})             // mov [rsp+0x48], r11
     .b({0x48, 0x89, 0x44, 0x24, 0x50})             // mov [rsp+0x50], rax
     .b({0x0F, 0x11, 0x44, 0x24, 0x58})             // movups [rsp+0x58], xmm0
     .b({0x0F, 0x11, 0x4C, 0x24, 0x68})             // movups [rsp+0x68], xmm1
     .b({0x0F, 0x11, 0x54, 0x24, 0x78})             // movups [rsp+0x78], xmm2
     .b({0x0F, 0x11, 0x9C, 0x24, 0x88, 0x00, 0x00, 0x00}) // movups [rsp+0x88], xmm3
     .b({0x0F, 0x11, 0xA4, 0x24, 0x98, 0x00, 0x00, 0x00}) // movups [rsp+0x98], xmm4
     .b({0x0F, 0x11, 0xAC, 0x24, 0xA8, 0x00, 0x00, 0x00}) // movups [rsp+0xA8], xmm5
     .b({0x48, 0xB8}).u64(reinterpret_cast<std::uint64_t>(&OnLoadClear28f4))
     .b({0xFF, 0xD0})                               // call rax
     .b({0x0F, 0x10, 0xAC, 0x24, 0xA8, 0x00, 0x00, 0x00}) // movups xmm5, [rsp+0xA8]
     .b({0x0F, 0x10, 0xA4, 0x24, 0x98, 0x00, 0x00, 0x00}) // movups xmm4, [rsp+0x98]
     .b({0x0F, 0x10, 0x9C, 0x24, 0x88, 0x00, 0x00, 0x00}) // movups xmm3, [rsp+0x88]
     .b({0x0F, 0x10, 0x54, 0x24, 0x78})             // movups xmm2, [rsp+0x78]
     .b({0x0F, 0x10, 0x4C, 0x24, 0x68})             // movups xmm1, [rsp+0x68]
     .b({0x0F, 0x10, 0x44, 0x24, 0x58})             // movups xmm0, [rsp+0x58]
     .b({0x48, 0x8B, 0x44, 0x24, 0x50})             // mov rax, [rsp+0x50]
     .b({0x4C, 0x8B, 0x5C, 0x24, 0x48})             // mov r11, [rsp+0x48]
     .b({0x4C, 0x8B, 0x54, 0x24, 0x40})             // mov r10, [rsp+0x40]
     .b({0x4C, 0x8B, 0x4C, 0x24, 0x38})             // mov r9,  [rsp+0x38]
     .b({0x4C, 0x8B, 0x44, 0x24, 0x30})             // mov r8,  [rsp+0x30]
     .b({0x48, 0x8B, 0x54, 0x24, 0x28})             // mov rdx, [rsp+0x28]
     .b({0x48, 0x8B, 0x4C, 0x24, 0x20})             // mov rcx, [rsp+0x20]
     .b({0x48, 0x81, 0xC4, 0xB8, 0x00, 0x00, 0x00}) // add rsp, 0xB8
     .raw(kOrig, sizeof(kOrig))
     .jmpAbs(kLoadClear28f4 + sizeof(kOrig));
    const std::uintptr_t stub = g_arena.Commit(e);
    return stub != 0 && g_arena.PatchJump(kLoadClear28f4, sizeof(kOrig), stub);
}

} // namespace

void Install()
{
    if (g_installed) return;
    if (!g_arena.Init(EXE + 0x1000, EXE + 0x2E13000, 0x1000)) {
        Log("audio-fix: failed to reserve near arena");
        return;
    }
    const bool gateOk = InstallAreaTransGate();
    const bool obsOk  = gateOk && InstallLoadClearObserver();
    (void)g_arena.SealExecuteRead();
    g_installed = gateOk && obsOk;
    if (g_installed) {
        Log("audio-fix: installed area-transition pairing guard");
    } else {
        Log("audio-fix: incomplete install (gate=%d obs=%d)", gateOk ? 1 : 0, obsOk ? 1 : 0);
    }
}

bool Installed() { return g_installed; }

} // namespace audio_fix
