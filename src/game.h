#pragma once
// ============================================================================
//  game.h —— 游戏版本 15.23.00 的地址，全部出自 INQ.CT（原作者 年糕狗三世，
//  QCanon 中文化）。MonsterHunterWorld.exe 没有开 ASLR，基址固定 0x140000000。
// ============================================================================
#include <windows.h>
#include <cstdint>
#include <cstring>

namespace game {

constexpr std::uintptr_t EXE = 0x140000000;

// ---- 挂钩点（固定 RVA 的，后面跟着原始字节，用来核对版本和是否被别的模组改过）----
constexpr std::uintptr_t kBaseLoad   = EXE + 0x1B6797F;   // call +130EAB0
constexpr std::uintptr_t kBaseLoad2  = EXE + 0x1B66D80;   // call +1AC0FC0
constexpr std::uintptr_t kQuickLoad  = EXE + 0x1B71825;   // call +1B6F2E0
constexpr std::uintptr_t kMantleLoad = EXE + 0x1195720;   // push rbx ; sub rsp,40 ; mov rbx,rcx ; call ...
// ---- 用特征码找的 ----
constexpr const char* kAobApplyResetAndEquip = "48 8B CB FF 50 70 8B 4B 58";
constexpr const char* kAobQuestLoad = "F7 81 98 22 00 00 11 00 00 80 48 8B D9 0F 84 8F 00 00 00 F3";

// ---- 常量补丁 ----
constexpr std::uintptr_t kQuickReset  = EXE + 0x1B71596;  // dd 4 → 5（代码段里的立即数）
// 旧读屏障位置仅保留给隔离回归检查，生产不再改写这三条指令。
// BIQ 使用自身道具命令表免确认，原生菜单读取用户设置不受影响。
constexpr std::uintptr_t kItemSetRead1 = EXE + 0x1D3A2F8;  // movzx ecx,[rax+0x140415]
constexpr std::uintptr_t kItemSetRead2 = EXE + 0x1D3A6B0;  // movzx r15d,[rax+0x140415]
constexpr std::uintptr_t kItemSetRead3 = EXE + 0x1D3AA5D;  // movzx ecx,[rax+0x140415]
constexpr std::uintptr_t kBlackOut1   = EXE + 0x2FC6A1C;  // float 1.4 → 0.1
constexpr std::uintptr_t kBlackOut2   = EXE + 0x33F4F58;  // float 0.5 → 0.1

// ---- 全局指针 ----
constexpr std::uintptr_t pSave      = EXE + 0x5013950;    // 存档：+A8 基址，+A0 当前存档号，每档 0x26CC00
constexpr std::uintptr_t pUiBase    = EXE + 0x51C4640;    // +278 → UI 管理
constexpr std::uintptr_t pQuest     = EXE + 0x500ED30;    // 任务状态机
constexpr std::uintptr_t pFood      = EXE + 0x500ECA0;    // 猫饭
constexpr std::uintptr_t pPlayerA   = EXE + 0x50EC7E8;    // +108 → 玩家
constexpr std::uintptr_t pPlayerB   = EXE + 0x50EC750;    // +108 → 玩家（据点状态）
constexpr std::uintptr_t pPlayerRoot = EXE + 0x50139A0;   // 和模组制作器同一个：+50 = 玩家实体（在场景里）
constexpr std::uintptr_t pMhArea    = EXE + 0x51C42B8;    // sMhArea::Instance (verified 0x141ac0fc0 / 0x141ac1500)
constexpr std::uintptr_t pMhFade    = EXE + 0x500DED0;    // sMhFade::Instance (verified 0x141b6125e / 0x141ac15fd)
constexpr std::uintptr_t pMhNetwork = EXE + 0x51C46B8;    // sMhNetwork::Instance (verified 0x14025718f / 0x141b0c3c2)

// ---- sMhGUI / sMhNetwork 网络错误与弹窗状态（15.23 汇编核验）----
constexpr std::size_t kGuiModalStackCount     = 0x1438;   // uint32: modal stack count
constexpr std::size_t kGuiNetErrorQueueCount  = 0x13D50;  // uint32: queued alerts for uGUINetworkErrorWindow (0x141ad9fe2)
constexpr std::size_t kGuiNetErrorWindow      = 0x13D78;  // uGUINetworkErrorWindow* (0x141ad9fea)
constexpr std::size_t kGuiPluralNetWindow     = 0x13DC0;  // uGUIPluralNetworkWindow* (0x141ada10e)
constexpr std::size_t kGuiNetErrorWindowOpen  = 0x146C1;  // uint8: cached open flag (0x141ada0a1)
constexpr std::size_t kGuiPluralNetWindowOpen = 0x146C5;  // uint8: cached open flag (0x141ada146)
constexpr std::size_t kNetSessionPtrBase      = 0x258;    // nNetwork__Session* [2] (0=quest, 1=hub), +0x168 mDriver.mState
constexpr std::size_t kNetDriverState         = 0x168;    // int32: mDriver.mState (0=closed, 1=open, 6=transition)
constexpr std::size_t kNetOfflinePopupPending = 0x51C17;  // uint8: pending offline-mode popup (0x141b046b0 / 0x140257196)
constexpr std::size_t kNetSessionFsmBase      = 0x53388;  // int32 stride 0xAE0: session FSM (case 3 -> 0x22E)
constexpr std::size_t kNetSessionSubStateBase = 0x53390;  // int32 stride 0xAE0
constexpr std::size_t kNetSessionSubFsmBase   = 0x533A0;  // int32 stride 0xAE0 (case 3 -> 0x21E)
constexpr std::size_t kNetSessionStride       = 0xAE0;
constexpr std::size_t kAreaPtrCount           = 0x803C;   // uint32: mAreaPt
constexpr std::size_t kAreaStackBase          = 0x8048;   // void*[]
constexpr std::size_t kAreaReturnTitle        = 0xD314;   // uint8: return-to-title flag
constexpr std::size_t kAreaReturnTitleStep    = 0xD318;   // uint32: return-to-title step
constexpr std::size_t kAreaPauseFlag          = 0xD31C;   // uint8
constexpr std::size_t kAreaPendingStageId     = 0xD320;   // uint32
constexpr std::size_t kAreaPrevId             = 0xD324;   // uint32
constexpr std::size_t kAreaCurId              = 0xD328;   // uint32
constexpr std::size_t kAreaStageLoadPending   = 0xD330;   // uint8
constexpr std::size_t kFadeBlackFlag          = 0x50;     // uint8: fade done / black
constexpr std::size_t kFadeState              = 0x54;     // uint8
constexpr std::size_t kFadeTimer              = 0x74;     // float

// ---- 游戏里的函数/虚表（CT 里直接写成 exe+偏移的那些）----
constexpr std::uintptr_t kVtEquipApply   = EXE + 0x30CB600;
constexpr std::uintptr_t kEquipCmd       = EXE + 0x346D358;
constexpr std::uintptr_t kVtReset        = EXE + 0x30CBC90;   // CT 里写成绝对地址 0x1430CBC90
constexpr std::uintptr_t kResetCmd       = EXE + 0x30CA9B8;
constexpr std::uintptr_t kResetCmd2      = EXE + 0x3FC0EE0;
constexpr std::uintptr_t kQuestAcceptCmd = EXE + 0x32263D0;
constexpr std::uintptr_t kItemLoadoutCmd = EXE + 0x3460708;
constexpr std::uintptr_t kItemLoadoutCmd2 = EXE + 0x33F96F0;
constexpr std::uintptr_t kSystemMessage  = EXE + 0x1A540D0;   // 模组制作器在用的那个
constexpr std::uintptr_t kSystemMessageMgr = EXE + 0x500CE70;
constexpr std::uintptr_t kFnAreaSetSpawn = EXE + 0x1AC2600;   // sMhArea::setSpawnFlag (mov [rcx+0xD2D0], edx; ret)
constexpr std::uintptr_t kFnAreaLoadStage = EXE + 0x1AC0FC0;  // sMhArea::loadStage(area, stageId, flag)
constexpr std::uintptr_t kFnQuestCancelAccepted = EXE + 0x1B661E0; // cancels active/accepted quest safely via LeaveQuest

constexpr std::uint32_t kSaveSlotSize = 0x26CC00;

// ---- 内存读写。处理函数跑在游戏线程里，指针链断了就当没事发生，别把游戏带崩 ----
inline bool Readable(std::uintptr_t a, std::size_t n)
{
    if (a < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!::VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
    const std::uintptr_t end  = base + mbi.RegionSize;
    return a >= base && n <= end - a;
}

inline bool Writable(std::uintptr_t a, std::size_t n)
{
    if (a < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!::VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    constexpr DWORD kWriteMask = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & kWriteMask) == 0) return false;
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
    const std::uintptr_t end  = base + mbi.RegionSize;
    return a >= base && n <= end - a;
}

inline bool SafeCopyRead(std::uintptr_t a, void* dst, std::size_t n) noexcept
{
    if (!Readable(a, n)) return false;
#ifdef _MSC_VER
    __try {
        std::memcpy(dst, reinterpret_cast<const void*>(a), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#else
    std::memcpy(dst, reinterpret_cast<const void*>(a), n);
    return true;
#endif
}

inline bool SafeCopyWrite(std::uintptr_t a, const void* src, std::size_t n) noexcept
{
    if (!Writable(a, n)) return false;
#ifdef _MSC_VER
    __try {
        std::memcpy(reinterpret_cast<void*>(a), src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#else
    std::memcpy(reinterpret_cast<void*>(a), src, n);
    return true;
#endif
}

template <class T> inline T Rd(std::uintptr_t a)
{
    T v{};
    if (!SafeCopyRead(a, &v, sizeof(T))) v = T{};
    return v;
}
template <class T> inline bool Wr(std::uintptr_t a, T v)
{
    return SafeCopyWrite(a, &v, sizeof(T));
}
inline std::uintptr_t P(std::uintptr_t a) { return Rd<std::uintptr_t>(a); }

// 当前存档的基址（CT：[[+5013950]+A8] + [[+5013950]+A0]*26CC00）
inline std::uintptr_t SaveSlot()
{
    const std::uintptr_t s = P(pSave);
    if (!s) return 0;
    const std::uintptr_t base = P(s + 0xA8);
    const std::uint64_t idx = Rd<std::uint64_t>(s + 0xA0);
    return (base && idx < 3) ? base + idx * kSaveSlotSize : 0;
}
inline std::uintptr_t Ui() { const std::uintptr_t b = P(pUiBase); return b ? P(b + 0x278) : 0; }
inline bool InScene() { const std::uintptr_t m = P(pPlayerRoot); return m && P(m + 0x50); }

} // namespace game
