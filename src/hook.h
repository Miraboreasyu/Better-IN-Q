#pragma once
// ============================================================================
//  hook.h —— 往游戏代码中间插一刀（底层由 third_party/mhw_hook 提供）
//
//  在游戏模块 ±2GB 内通过 mhw_hook::CtxArena 分配近端桩内存（向上优先扫描 +
//  向下回退 + 自动多块扩容 + 可选 W^X 封页），并通过进程级互斥锁序列化 .text
//  代码页写入，与其它基于 mhw_hook 的插件安全共存。
// ============================================================================
#include "mhw_hook/ctx_hook.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hook {

using Ctx     = mhw_hook::Ctx;
using Handler = mhw_hook::CtxHandler;
using Emitter = mhw_hook::Emitter;

// 在 [lo, hi) 这段模块的 ±2GB 内要一块可执行内存（支持自动多块扩容）。只需调一次。
bool InitArena(std::uintptr_t lo, std::uintptr_t hi, std::size_t size = 0x4000);
// 所有桩写完后将 arena 封为严格 W^X（PAGE_EXECUTE_READ）。
bool SealArena();
std::uintptr_t ArenaBase();

// 把 Emitter 的内容放进 arena，返回地址（0 = 放不下或已封页）
std::uintptr_t Commit(const Emitter& e);

// site 处 len(>=5) 字节改成 jmp stub + nop 填满。stub 必须在 rel32 范围内。
bool PatchJump(std::uintptr_t site, std::size_t len, std::uintptr_t stub);

// 写代码段/数据段（经进程级互斥锁 + SEH 保护改页权限，写完刷指令缓存）
bool WriteMem(std::uintptr_t addr, const void* bytes, std::size_t n);

// 上下文钩子：site 处 len 字节换成跳转。stub 保存全部通用寄存器、rflags 和 xmm0-5，
// 调 handler(Ctx*)，恢复后执行 displaced（被覆盖的原指令，原样复制，不得含 RIP 相对寻址），
// 再跳回 site+len。
bool InstallCtxHook(std::uintptr_t site, std::size_t len, Handler h,
                    const std::uint8_t* displaced, std::size_t dlen);

// 「call 闸门」：site 是一条 5 字节 call rel32。仅当 *enabled != 0 且
// *flag == skipWhen 时跳过这次调用（setOnSkip >= 0 时顺手把 *flag 改成它），
// 否则照常调用原目标。inflight 覆盖整段判定/写回/跳转，运行时停用可等闸门排空。
bool InstallCallGate(std::uintptr_t site, volatile std::int32_t* flag,
                     std::int32_t skipWhen, std::int32_t setOnSkip,
                     volatile std::int32_t* enabled = nullptr,
                     volatile std::int32_t* inflight = nullptr);

// 特征码查找，pattern 形如 "48 8B CB ?? 50"
std::vector<std::uintptr_t> FindAll(std::uintptr_t begin, std::size_t len, const char* pattern);

// 当前模块的 .text 范围
bool TextRange(std::uintptr_t moduleBase, std::uintptr_t& begin, std::size_t& len);

// 在模块的数据段（不可执行的节：导入表、全局变量）里找所有等于 oldPtr 的 8 字节对齐指针，
// 换成 newPtr。用来拦游戏调用的系统函数：exe 有 Steam 壳，导入表要运行时才解开，只能按值找。
// [skipLo, skipHi) 里的不换（存原函数指针的表本身）。返回换了几处，where 里追加「节名+偏移 」。
int ReplaceModulePointers(std::uintptr_t moduleBase, void* oldPtr, void* newPtr,
                          const void* skipLo = nullptr, const void* skipHi = nullptr,
                          std::string* where = nullptr);

} // namespace hook
