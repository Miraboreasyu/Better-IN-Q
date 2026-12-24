#pragma once
// ============================================================================
//  earfix.h —— 音效丢失的修复：读盘时把「按角色算距离」的开关拨回去
//
//  移植自 goldenplums2003/Better-IN-Q (MIT, commit 10a8a60)：
//  游戏里听声音的位置一直在镜头上。平时音效管理器（sMhWwiseManager）有个开关（+0x990）
//  是开着的：发给 Wwise 的声源位置，方向按镜头、距离按「声源到角色」算，所以镜头离角色几米远，
//  自己身上的声音照样是贴身的响度。
//  讨伐成功的击杀镜头一开始就把它关掉（0x140585A91 → 0x141B1E860），正常放完再打开
//  （0x140585B4C → 0x141B1E850）。
//  结算画面按重开，任务状态直接跳走，镜头对象跟着场景一起销毁，没走到「放完」，开关就一直停在关：
//  之后自己身上的声音全按到镜头的距离衰减，变轻、发闷，远一点的完全没有，直到退游戏。
//
//  煌黑龙任务失败的镜头（只在场景 409）也会关它（0x141273E78），一样会被重开打断。
//
//  读盘开始时旧场景已经结束，它的镜头用不着这个开关了；新场景要用（开场演出）会自己再关、再开。
//  另外留一道保险：没在读盘却连续关了 30 秒（这些镜头都只有几秒到十几秒），也拨回去。
// ============================================================================
#include "game.h"

#include <cstdint>
#include <cstring>

namespace earfix {

constexpr std::uintptr_t kMgr  = game::EXE + 0x500EA70;    // sMhWwiseManager*
constexpr std::uintptr_t kOn   = game::EXE + 0x1B1E850;    // mov byte [rcx+0x990], 1 ; ret
constexpr std::uintptr_t kOff  = game::EXE + 0x1B1E860;    // mov byte [rcx+0x990], 0 ; ret
constexpr std::uintptr_t kFlag = 0x990;
constexpr std::uint8_t kOnBytes[]  = {0xC6, 0x81, 0x90, 0x09, 0x00, 0x00, 0x01, 0xC3};
constexpr std::uint8_t kOffBytes[] = {0xC6, 0x81, 0x90, 0x09, 0x00, 0x00, 0x00, 0xC3};

// 是不是认识的游戏版本：开、关两个函数字节都和 15.23 一致才启用
inline bool Known(std::uintptr_t on = kOn, std::uintptr_t off = kOff)
{
    std::uint8_t onBuf[sizeof(kOnBytes)]{};
    std::uint8_t offBuf[sizeof(kOffBytes)]{};
    return game::SafeCopyRead(on, onBuf, sizeof(onBuf)) &&
           game::SafeCopyRead(off, offBuf, sizeof(offBuf)) &&
           std::memcmp(onBuf, kOnBytes, sizeof(kOnBytes)) == 0 &&
           std::memcmp(offBuf, kOffBytes, sizeof(kOffBytes)) == 0;
}

inline int StateAt(std::uintptr_t obj)
{
    if (!obj) return -1;
    std::uint8_t v = 0;
    if (!game::SafeCopyRead(obj + kFlag, &v, 1)) return -1;
    return v <= 1 ? static_cast<int>(v) : -1;
}

// 1 开 / 0 关 / -1 读不到（管理器还没建好，或者值不是 0 和 1）
inline int State(std::uintptr_t mgr = kMgr)
{
    return StateAt(game::P(mgr));
}

struct Keeper {
    bool wasLoading = false;
    int last = -1;
    std::uint64_t offSince = 0;   // 从什么时候起一直关着（毫秒；0 = 没关着，或者在读盘）
    enum { kNone = 0, kChanged = 1, kRestored = 2, kTimeout = 4 };
    static constexpr std::uint64_t kMaxOffMs = 30000;

    // 每拍一次，now 是毫秒时刻。返回位掩码：
    // kChanged：开关变了（写日志用）；kRestored：读盘开始时停在关，已拨回开；kTimeout：关了太久，已拨回开
    int Step(bool loading, std::uint64_t now, std::uintptr_t mgr = kMgr)
    {
        const bool begin = loading && !wasLoading;
        wasLoading = loading;
        const std::uintptr_t obj = game::P(mgr);
        const int s = StateAt(obj);
        int r = s != last ? kChanged : kNone;
        last = s;
        if (s != 0 || loading) {
            offSince = 0;
        } else if (!offSince || now < offSince) {
            offSince = now ? now : 1;
        }
        const bool tooLong = offSince && now >= offSince && (now - offSince) > kMaxOffMs;
        if ((begin || tooLong) && s == 0 && game::Wr<std::uint8_t>(obj + kFlag, 1)) {
            last = 1;
            offSince = 0;
            r |= begin ? kRestored : kTimeout;
        }
        return r;
    }
};

}   // namespace earfix
