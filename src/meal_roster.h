#pragma once
// ============================================================================
//  meal_roster.h —— 猫饭写在哪：玩家名册里本机玩家的那一格
//
//  移植自上游 goldenplums2003/Better-IN-Q (MIT, commit 4eb4aa3)。
//  [exe+500ECA0] 是玩家名册，从 +40 起 24 格，每格 0x740 字节：+8 玩家标识，+10 / +14 在两种联机会话里的编号
//  （都小于 0 = 空格），+3A8 猫饭的 8 个数。本机玩家的标识在名册的 +AE40，游戏自己也是拿它一格格找的。
//  老 IN-Q（CT）写死了 +19A8，那是第 3 格：开游戏时选存档界面先占了 0、1、2 格，本机玩家排在后面正好是第 3 格。
//  可那三格后来会空出来，本机玩家要是重新登记过，就会换到前面的空格里，写第 3 格就吃不上了。
// ============================================================================
#include <cstdint>
#include <cstring>

struct Roster {
    static constexpr int kCount = 24, kFirst = 0x40, kSize = 0x740, kMeal = 0x3A8, kLocalKey = 0xAE40;
    static constexpr int kBytes = kLocalKey + 8;   // 读名册要读到这里
    static constexpr int kLegacySlot = 3;          // CT 写死的 +19A8

    template <class T> static T At(const std::uint8_t* r, int off)
    {
        T v;
        std::memcpy(&v, r + off, sizeof(T));
        return v;
    }
    static bool Used(const std::uint8_t* r, int i)
    {
        const int e = kFirst + i * kSize;
        return At<std::int32_t>(r, e + 0x10) >= 0 || At<std::int32_t>(r, e + 0x14) >= 0;
    }
    // 本机玩家在第几格，不在册返回 -1
    static int LocalSlot(const std::uint8_t* r)
    {
        const std::uint64_t key = At<std::uint64_t>(r, kLocalKey);
        for (int i = 0; i < kCount; ++i)
            if (Used(r, i) && At<std::uint64_t>(r, kFirst + i * kSize + 8) == key) return i;
        return -1;
    }
    static int MealOffset(int slot) { return kFirst + slot * kSize + kMeal; }
};
