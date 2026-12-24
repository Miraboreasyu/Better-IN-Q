#pragma once
// ============================================================================
//  ui.h —— 面板本身（只画界面、处理按键，不碰游戏内存）
//
//  界面原则（参考 Revolut）：每一页只突出一件事。主页最大的是当前任务名，
//  最显眼的是「重开」大按钮，其余操作是一排圆按钮。层次靠字号和留白，不靠装饰。
//  手柄：十字键/左摇杆移动，A 确认，B 返回（主页按 B 关面板），往左进左侧栏切页。
// ============================================================================
#include <string>
#include <vector>

#include "config.h"

namespace ui {

struct LoadoutName {
    int number;          // 游戏里的编号（道具 = 列表显示编号；装备 = 存放格）
    std::string name;
    int store = 0;       // 道具套装的存放格（跟显示编号可能不同）；装备与 number 相同
};

// 面板和外界只通过它打交道。Draw 在渲染线程里调用，调用方持锁。
// 面板只「提请求」，真正干活（动游戏内存、写盘）由主循环看到请求后去做。
struct Model {
    std::string imeComposition;
    std::vector<std::string> imeCandidates;
    int imeSelected = -1;
    Config* cfg = nullptr;
    bool ready = false;                   // 重开功能装上了没有
    std::string version;
    std::string status;                   // 底部提示（最近一条）
    std::vector<LoadoutName> equipNames;  // 游戏里的装备套装名（打开面板时刷新）
    std::vector<LoadoutName> palicoNames; // Real, named Palico loadouts; number is the stable 1-based ID.
    std::vector<LoadoutName> itemNames;   // 游戏里的道具套装名（按显示编号）

    bool reqRestart = false;              // 立刻重开（接任务 → 出发）
    bool reqResetOnly = false;            // 只重置任务：回据点，不接任务也不出发
    bool reqApplyEquip = false;           // 显式套用/取消/编辑当前装备：主循环排队换装，不重开
    bool reqSave = false;
    int slot = 1;                         // Automatically associated game slot (1..3).
    bool reqSlot = false;                 // 玩家切了存档位，要换配置                 // 配置改了，存盘并生效
    bool reqClose = false;                // 关面板
    bool reqImportInq = false;            // 文件选择框里挑好了 config.txt：请求导入
    std::wstring inqPath;                 // 挑中的原版 config.txt（导入完清空）
    bool reqResetView = false;            // Main requests render-thread editor/capture reset after import.
    bool reqExportSettings = false;       // Main writes a timestamped .biq under backupsDir.
    bool reqImportSettings = false;       // Set only after explicit overwrite confirmation.
    std::wstring settingsPath;           // Confirmed backup source; main consumes and clears.
    std::wstring backupsDir;             // Main initializes to plugin directory + Backups.

    // 只读更新提示（仅通知 + 按钮打开浏览器，不下载或替换 DLL）
    bool reqCheckUpdate = false;
    bool reqOpenUpdateUrl = false;
    bool reqResetUpdate = false;
    int updateState = 0;                  // 0 Idle / 1 Checking / 2 UpToDate / 3 UpdateAvailable / 4 Failed
    std::string updateLatest;
    std::string updateUrl;
    std::string updateError;
    bool updateUnknownCommit = false;

    // 设置快捷键：主循环每轮填现在按着的键，面板录完写回配置
    unsigned padHeld = 0;                 // 手柄（XINPUT_GAMEPAD_* 位 + kPadLT/kPadRT，见 input.h）
    std::vector<int> keysHeld;            // 键盘（只在录快捷键时填）
    bool capturing = false;               // 面板正在录快捷键：主循环别把按键当快捷键触发
};

// ImGui 上下文建好后调一次。scale = 屏幕高度 / 1080。
void Init(float scale);
// 每次打开面板时调：退出列表移动 / 录键模式，回到主页、焦点放在「重开」上
void OnOpen(Model& m);
// 每帧
void Draw(Model& m, float screenW, float screenH);

// 预览工具用：直接跳到某页。0 主页 1 换任务 2 套装 3 套装编辑 4 猫饭 5 猫饭编辑 6 设置
void DebugGo(int page, int editIndex);
// 测试用：当前在哪一页（同上编号），焦点是不是在左侧栏
int DebugPage();
// Last rendered operation strip; source: 0 gamepad, 1 keyboard, 2 mouse.
int DebugHintSource();
std::string DebugHintText();
float DebugHintHeight();
bool DebugHintLayout(float& top, float& bottom, float& contentBottom);
// Actual unwrapped, rendered hint geometry (not the clipping rectangle).
struct DebugHintGeometry {
    int rows = 0;
    float textLeft = 0, textRight = 0, textTop = 0, textBottom = 0;
    float availableLeft = 0, availableRight = 0;
    float leftActionsRight = 0, rightActionsLeft = 0; // Actual single-row partition edges.
    int leftActionCount = 0, rightActionCount = 0;
    float separatorLeft = 0, separatorRight = 0, separatorY = 0, sidebarBottom = 0;
};
int DebugHintRows();
DebugHintGeometry DebugHintBounds();
std::vector<std::string> DebugHintItems(); // Actual displayed semantic key/action groups, in reading order.
struct DebugHintRowGeometry {
    float left = 0, right = 0, top = 0, bottom = 0;
    int groupCount = 0;
    float gapMin = 0, gapMax = 0;
};
std::vector<DebugHintRowGeometry> DebugHintRowBounds();
struct DebugHintIconGeometry {
    int keycaps = 0, padButtons = 0, shoulders = 0, directional = 0, specialGlyphs = 0;
    int stickPress = 0; // Joystick glyphs with a geometric downward press arrow.
    float maxCenterError = 0;
};
DebugHintIconGeometry DebugHintIcons();
struct DebugImeGeometry { int candidates=0, rows=0; bool preedit=false; float left=0,top=0,right=0,bottom=0; };
DebugImeGeometry DebugImeBounds();
struct DebugFoodPreviewGeometry {
    bool visible = false, fromPopup = false;
    int foodId = 0;
    float left = 0, right = 0, top = 0, bottom = 0;
    float anchorLeft = 0, anchorRight = 0, anchorTop = 0, anchorBottom = 0;
};
DebugFoodPreviewGeometry DebugFoodPreviewBounds();
std::string DebugFoodPreviewText();

// 猫饭页列表里当前会出现哪些编号（含「删掉但还有人在用」的那几份，按显示顺序）
std::vector<int> FoodRowIds(const Config& c);
// 上一个测试帧里套装/猫饭列表的滚动位置（用来确认移动模式会滚列表）
bool DebugSidebarFocused();
int DebugSidebarFocusIndex();   // 这一帧焦点在侧栏第几格（-1 = 不在侧栏）
float DebugFrameHeight();       // 这一帧画出来的外框有多高（换页时有过渡）
// 测试用：直接开始录设置页第 row 个快捷键（0 重开 1 面板）的手柄 / 键盘那一组
void DebugStartCapture(Model& m, int row, bool pad);
std::string DebugCaptureWhy();
// 预览 / 宣传图用：往「换任务」的搜索框里填字
void DebugSetSearch(const char* text);
void DebugFocusClearAll();
void DebugFocusState();
void DebugRadioInfo(unsigned long long& id, int& focused, unsigned long long& nav);
void DebugIds(unsigned long long& back, unsigned long long& r0, unsigned long long& r1);
const char* DebugNavWindowName();
void DebugWindowInfo(int& navwin_h, int& clip_h);         // 测试用：把焦点放到设置页的「插件状态」单选上      // 测试用：把焦点放到设置页的「清空」按钮
int DebugClearStage();          // 两级确认走到第几层（0 = 没弹）
// 预览用：直接弹出「选原版 config.txt」的选择框 / 关掉它
void DebugOpenPick();
void DebugClosePick();
// 预览用：直接弹出「改名」输入框 / 关掉它
void DebugOpenDelete(); // One-shot request for the next edit-page frame.
void DebugOpenRename();
void DebugCloseRename();
// 预览用：直接进「移动顺序」模式（kind 1 = 套装，2 = 猫饭）/ 直接新建一套并弹起名框
void DebugMove(int kind, int id);
float DebugListScroll();
int DebugListFocusId();   // 上帧列表里真正聚焦的稳定条目 ID（0 = 不在列表）
bool DebugMoveActive();   // 现在是不是在移动模式
int DebugMoveId();        // 正在移动的那一项的编号（0 = 没有）
// 测试用：按起名框的规则截断一段名字（验证是按「字」算而不是按字节）
std::string DebugClampName(const char* utf8);
void DebugNewSet(Model& m);

} // namespace ui
