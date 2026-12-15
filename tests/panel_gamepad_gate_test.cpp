#include "../src/panel_gamepad_gate.h"
#include <cstdio>

static int failures = 0;
#define CHECK(condition, label) do { if (!(condition)) { std::printf("FAIL: %s\n", label); ++failures; } } while (0)

// Apply the key portion of the event queue just as NewFrame would; intentionally
// retain selected events in the repeat test to exercise trickled queue safety.
static void Consume(ImGuiContext& ctx)
{
    for (const ImGuiInputEvent& e : ctx.InputEventsQueue) {
        if (e.Type != ImGuiInputEventType_Key) continue;
        ImGuiKeyData* data = ImGui::GetKeyData(&ctx, (ImGuiKey)e.Key.Key);
        data->Down = e.Key.Down;
        data->AnalogValue = e.Key.AnalogValue;
    }
    ctx.InputEventsQueue.clear();
}
int main()
{
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    overlay::PanelGamepadReleaseGate gate;
    gate.Arm();
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, true);
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, true);
    io.AddKeyEvent(ImGuiKey_Space, true);
    gate.Filter(*ctx);
    Consume(*ctx);
    CHECK(!ImGui::GetKeyData(ImGuiKey_GamepadFaceDown)->Down, "opening A suppressed");
    CHECK(!ImGui::GetKeyData(ImGuiKey_GamepadFaceRight)->Down, "opening B suppressed");
    CHECK(ImGui::GetKeyData(ImGuiKey_Space)->Down, "keyboard untouched");
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, true);
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, true);
    gate.Filter(*ctx);
    // Leave a rewritten event queued to simulate ImGui input trickling.
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, true);
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, true);
    gate.Filter(*ctx);
    Consume(*ctx);
    CHECK(!ImGui::GetKeyData(ImGuiKey_GamepadFaceDown)->Down, "held A remains suppressed across frames");
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, true);
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, true);
    gate.Filter(*ctx); Consume(*ctx);
    CHECK(!ImGui::GetKeyData(ImGuiKey_GamepadFaceDown)->Down, "trickled synthetic release did not unblock A");
    // Release A: AddKeyEvent(false) is deduplicated because the filtered state
    // already is false. B remains physically held and produces another event.
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, false);
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, true);
    gate.Filter(*ctx); Consume(*ctx);
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, true);
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, true);
    gate.Filter(*ctx); Consume(*ctx);
    CHECK(ImGui::GetKeyData(ImGuiKey_GamepadFaceDown)->Down, "fresh A works after deduplicated physical release");
    CHECK(!ImGui::GetKeyData(ImGuiKey_GamepadFaceRight)->Down, "B still blocked until its own release");
    gate.Arm();
    gate.Filter(*ctx); Consume(*ctx);
    CHECK(!ImGui::GetKeyData(ImGuiKey_GamepadFaceDown)->Down, "reopen clears stale down state without queued event");

    // 回归 H10：dwPacketNumber 未变时 ImGui_ImplWin32_UpdateGamepads 不发事件，
    // packetUnchanged=true 必须保持 blocked_，防止松手错帧把残余键泄漏进面板。
    gate.Arm();
    io.AddKeyEvent(ImGuiKey_GamepadFaceLeft, true);
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, true);
    gate.Filter(*ctx, false); Consume(*ctx);
    CHECK(gate.HasBlocked(), "H10: X and B armed as blocked");
    // 第 2 帧 dwPacketNumber 未变：队列无事件，但键依然被物理按住
    gate.Filter(*ctx, true); Consume(*ctx);
    CHECK(gate.HasBlocked(), "H10: unchanged packet keeps held buttons blocked");
    // 第 3 帧松开 X 但 B 仍按着，后端重新发 B=true，必须继续拦截 B
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, true);
    gate.Filter(*ctx, false); Consume(*ctx);
    CHECK(!ImGui::GetKeyData(ImGuiKey_GamepadFaceRight)->Down, "H10: remaining held B stays suppressed after unchanged packet");

    ImGui::DestroyContext(ctx);
    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
