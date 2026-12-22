#pragma once

// ---------------------------------------------------------------------------
// Input and keyboard bridge
//
// This header owns everything that translates Android input into Dear ImGui's
// event queue: MotionEvent action/tool/button constants, the hit-rect cache
// used to decide whether a touch belongs to the overlay, the Android keycode
// mapping, and the soft-keyboard dialog bridge (text/cursor/selection edits
// exchanged with the Java EditText).
//
// native_imgui.cpp keeps only the JNI entry points and the ImGui context
// lifecycle; all state and translation logic lives here.
// ---------------------------------------------------------------------------

#include <float.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <string>

#include <android/keycodes.h>

#include "imgui.h"
#include "imgui_internal.h"

namespace input_bridge {

// Android MotionEvent constants (defined explicitly so API 21 NDK builds
// without API 23 headers).
inline constexpr int kActionDown = 0;
inline constexpr int kActionUp = 1;
inline constexpr int kActionMove = 2;
inline constexpr int kActionCancel = 3;
inline constexpr int kActionHoverMove = 7;
inline constexpr int kActionScroll = 8;
inline constexpr int kActionButtonPress = 11;
inline constexpr int kActionButtonRelease = 12;

inline constexpr int kToolTypeStylus = 2;
inline constexpr int kToolTypeMouse = 3;
inline constexpr int kToolTypeEraser = 4;

inline constexpr int kButtonPrimary = 1;
inline constexpr int kButtonSecondary = 2;
inline constexpr int kButtonTertiary = 4;

inline constexpr int kInputFlagMultiline = 1 << 0;
inline constexpr int kInputFlagPassword = 1 << 1;
inline constexpr int kInputFlagUppercase = 1 << 2;

inline constexpr int kMetaShift = 1 << 0;
inline constexpr int kMetaCtrl = 1 << 1;
inline constexpr int kMetaAlt = 1 << 2;

// ---------------------------------------------------------------------------
// Hit-rect cache: the rendered ImGui windows, in surface coordinates. The Java
// layer asks whether a touch starts inside the menu so the rest of the game
// keeps receiving input outside the overlay.
// ---------------------------------------------------------------------------
struct HitRect {
    float x1;
    float y1;
    float x2;
    float y2;
};

inline constexpr int kMaxHitRects = 64;
inline HitRect g_HitRects[kMaxHitRects];
inline int g_HitRectCount = 0;
inline pthread_mutex_t g_HitRectMutex = PTHREAD_MUTEX_INITIALIZER;

// ---------------------------------------------------------------------------
// Soft-keyboard dialog bridge
//
// In overlay mode the ImGui surface is not the focused window of the game,
// so the IME cannot be attached to it reliably. Instead the Java layer shows
// a small EditText dialog (looks like the IME's text bar above the keyboard)
// and hands the confirmed text back here. Text is exchanged through this
// mutex-protected snapshot so the UI thread never touches the ImGui context.
// ---------------------------------------------------------------------------
struct TextEditOp {
    uint64_t seq;
    int delStart;
    int delLen;
    std::string insertText;
};

inline pthread_mutex_t g_TextInputMutex = PTHREAD_MUTEX_INITIALIZER;
inline std::string g_TextInputSnapshot;
inline int g_TextInputCursorSnapshot = 0;
inline int g_TextInputFlagsSnapshot = 0;
inline bool g_TextInputSnapshotValid = false;
inline std::deque<TextEditOp> g_PendingEdits;
inline uint64_t g_ProcessedInputSeq = 0;
inline int g_PendingSelStart = 0;
inline int g_PendingSelEnd = 0;
inline bool g_HasPendingSelection = false;
inline bool g_CommitTextInput = false;
inline bool g_CancelTextInput = false;
inline std::atomic<uint64_t> g_LatestAckSeq(0);

// Clears both caches when the ImGui context is destroyed.
inline void ResetAll() {
    pthread_mutex_lock(&g_HitRectMutex);
    g_HitRectCount = 0;
    pthread_mutex_unlock(&g_HitRectMutex);

    pthread_mutex_lock(&g_TextInputMutex);
    g_TextInputSnapshot.clear();
    g_TextInputCursorSnapshot = 0;
    g_TextInputFlagsSnapshot = 0;
    g_TextInputSnapshotValid = false;
    g_PendingEdits.clear();
    g_ProcessedInputSeq = 0;
    g_PendingSelStart = 0;
    g_PendingSelEnd = 0;
    g_HasPendingSelection = false;
    g_CommitTextInput = false;
    g_CancelTextInput = false;
    pthread_mutex_unlock(&g_TextInputMutex);
    g_LatestAckSeq.store(0);
}

inline ImGuiKey AndroidKeyCodeToImGuiKey(int key_code) {
    switch (key_code) {
        case AKEYCODE_TAB:             return ImGuiKey_Tab;
        case AKEYCODE_DPAD_LEFT:       return ImGuiKey_LeftArrow;
        case AKEYCODE_DPAD_RIGHT:      return ImGuiKey_RightArrow;
        case AKEYCODE_DPAD_UP:         return ImGuiKey_UpArrow;
        case AKEYCODE_DPAD_DOWN:       return ImGuiKey_DownArrow;
        case AKEYCODE_PAGE_UP:         return ImGuiKey_PageUp;
        case AKEYCODE_PAGE_DOWN:       return ImGuiKey_PageDown;
        case AKEYCODE_MOVE_HOME:       return ImGuiKey_Home;
        case AKEYCODE_MOVE_END:        return ImGuiKey_End;
        case AKEYCODE_INSERT:          return ImGuiKey_Insert;
        case AKEYCODE_FORWARD_DEL:     return ImGuiKey_Delete;
        case AKEYCODE_DEL:             return ImGuiKey_Backspace;
        case AKEYCODE_SPACE:           return ImGuiKey_Space;
        case AKEYCODE_ENTER:           return ImGuiKey_Enter;
        case AKEYCODE_ESCAPE:          return ImGuiKey_Escape;
        case AKEYCODE_APOSTROPHE:      return ImGuiKey_Apostrophe;
        case AKEYCODE_COMMA:           return ImGuiKey_Comma;
        case AKEYCODE_MINUS:           return ImGuiKey_Minus;
        case AKEYCODE_PERIOD:          return ImGuiKey_Period;
        case AKEYCODE_SLASH:           return ImGuiKey_Slash;
        case AKEYCODE_SEMICOLON:       return ImGuiKey_Semicolon;
        case AKEYCODE_EQUALS:          return ImGuiKey_Equal;
        case AKEYCODE_LEFT_BRACKET:    return ImGuiKey_LeftBracket;
        case AKEYCODE_BACKSLASH:       return ImGuiKey_Backslash;
        case AKEYCODE_RIGHT_BRACKET:   return ImGuiKey_RightBracket;
        case AKEYCODE_GRAVE:           return ImGuiKey_GraveAccent;
        case AKEYCODE_NUMPAD_0:        return ImGuiKey_Keypad0;
        case AKEYCODE_NUMPAD_1:        return ImGuiKey_Keypad1;
        case AKEYCODE_NUMPAD_2:        return ImGuiKey_Keypad2;
        case AKEYCODE_NUMPAD_3:        return ImGuiKey_Keypad3;
        case AKEYCODE_NUMPAD_4:        return ImGuiKey_Keypad4;
        case AKEYCODE_NUMPAD_5:        return ImGuiKey_Keypad5;
        case AKEYCODE_NUMPAD_6:        return ImGuiKey_Keypad6;
        case AKEYCODE_NUMPAD_7:        return ImGuiKey_Keypad7;
        case AKEYCODE_NUMPAD_8:        return ImGuiKey_Keypad8;
        case AKEYCODE_NUMPAD_9:        return ImGuiKey_Keypad9;
        case AKEYCODE_NUMPAD_DOT:      return ImGuiKey_KeypadDecimal;
        case AKEYCODE_NUMPAD_DIVIDE:   return ImGuiKey_KeypadDivide;
        case AKEYCODE_NUMPAD_MULTIPLY: return ImGuiKey_KeypadMultiply;
        case AKEYCODE_NUMPAD_SUBTRACT: return ImGuiKey_KeypadSubtract;
        case AKEYCODE_NUMPAD_ADD:      return ImGuiKey_KeypadAdd;
        case AKEYCODE_NUMPAD_ENTER:    return ImGuiKey_KeypadEnter;
        case AKEYCODE_CTRL_LEFT:       return ImGuiKey_LeftCtrl;
        case AKEYCODE_SHIFT_LEFT:      return ImGuiKey_LeftShift;
        case AKEYCODE_ALT_LEFT:        return ImGuiKey_LeftAlt;
        case AKEYCODE_CTRL_RIGHT:      return ImGuiKey_RightCtrl;
        case AKEYCODE_SHIFT_RIGHT:     return ImGuiKey_RightShift;
        case AKEYCODE_ALT_RIGHT:       return ImGuiKey_RightAlt;
        case AKEYCODE_0:               return ImGuiKey_0;
        case AKEYCODE_1:               return ImGuiKey_1;
        case AKEYCODE_2:               return ImGuiKey_2;
        case AKEYCODE_3:               return ImGuiKey_3;
        case AKEYCODE_4:               return ImGuiKey_4;
        case AKEYCODE_5:               return ImGuiKey_5;
        case AKEYCODE_6:               return ImGuiKey_6;
        case AKEYCODE_7:               return ImGuiKey_7;
        case AKEYCODE_8:               return ImGuiKey_8;
        case AKEYCODE_9:               return ImGuiKey_9;
        case AKEYCODE_A:               return ImGuiKey_A;
        case AKEYCODE_B:               return ImGuiKey_B;
        case AKEYCODE_C:               return ImGuiKey_C;
        case AKEYCODE_D:               return ImGuiKey_D;
        case AKEYCODE_E:               return ImGuiKey_E;
        case AKEYCODE_F:               return ImGuiKey_F;
        case AKEYCODE_G:               return ImGuiKey_G;
        case AKEYCODE_H:               return ImGuiKey_H;
        case AKEYCODE_I:               return ImGuiKey_I;
        case AKEYCODE_J:               return ImGuiKey_J;
        case AKEYCODE_K:               return ImGuiKey_K;
        case AKEYCODE_L:               return ImGuiKey_L;
        case AKEYCODE_M:               return ImGuiKey_M;
        case AKEYCODE_N:               return ImGuiKey_N;
        case AKEYCODE_O:               return ImGuiKey_O;
        case AKEYCODE_P:               return ImGuiKey_P;
        case AKEYCODE_Q:               return ImGuiKey_Q;
        case AKEYCODE_R:               return ImGuiKey_R;
        case AKEYCODE_S:               return ImGuiKey_S;
        case AKEYCODE_T:               return ImGuiKey_T;
        case AKEYCODE_U:               return ImGuiKey_U;
        case AKEYCODE_V:               return ImGuiKey_V;
        case AKEYCODE_W:               return ImGuiKey_W;
        case AKEYCODE_X:               return ImGuiKey_X;
        case AKEYCODE_Y:               return ImGuiKey_Y;
        case AKEYCODE_Z:               return ImGuiKey_Z;
        default:                       return ImGuiKey_None;
    }
}

inline void ApplyMouseSource(ImGuiIO& io, int tool_type) {
    if (tool_type == kToolTypeMouse) {
        io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
    } else if (tool_type == kToolTypeStylus || tool_type == kToolTypeEraser) {
        io.AddMouseSourceEvent(ImGuiMouseSource_Pen);
    } else {
        io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    }
}

// Rebuilds the hit-rect cache from the currently active ImGui windows. Called
// once per frame after ImGui::Render().
inline void UpdateHitRects() {
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    const float pad = ImGui::GetStyle().WindowBorderHoverPadding;
    HitRect local_rects[kMaxHitRects];
    int count = 0;

    if (ctx != nullptr) {
        for (int i = 0; i < ctx->Windows.Size && count < kMaxHitRects; i++) {
            ImGuiWindow* w = ctx->Windows[i];
            if (w == nullptr || !w->Active || w->Hidden || w->IsFallbackWindow) {
                continue;
            }
            if ((w->Flags & ImGuiWindowFlags_NoMouseInputs) != 0) {
                continue;
            }
            ImRect r = w->Rect();
            local_rects[count].x1 = r.Min.x - pad;
            local_rects[count].y1 = r.Min.y - pad;
            local_rects[count].x2 = r.Max.x + pad;
            local_rects[count].y2 = r.Max.y + pad;
            count++;
        }
    }

    pthread_mutex_lock(&g_HitRectMutex);
    g_HitRectCount = count;
    if (count > 0) {
        memcpy(g_HitRects, local_rects, (size_t)count * sizeof(HitRect));
    }
    pthread_mutex_unlock(&g_HitRectMutex);
}

inline bool IsPointOnMenu(float x, float y) {
    pthread_mutex_lock(&g_HitRectMutex);
    bool hit = false;
    for (int i = 0; i < g_HitRectCount; i++) {
        const HitRect& r = g_HitRects[i];
        if (x >= r.x1 && x <= r.x2 && y >= r.y1 && y <= r.y2) {
            hit = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_HitRectMutex);
    return hit;
}

inline int ClampUtf8Offset(const char* data, int textLen, int offset, bool roundUp) {
    int pos = std::max(0, std::min(offset, textLen));
    if (data == nullptr) {
        return pos;
    }
    if (roundUp) {
        while (pos < textLen && ((unsigned char)data[pos] & 0xC0) == 0x80) {
            pos++;
        }
    } else {
        while (pos > 0 && ((unsigned char)data[pos] & 0xC0) == 0x80) {
            pos--;
        }
    }
    return pos;
}

/*
 * Applies live edit operations, cursor/selection sync, final commit, or cancel
 * coming from the Java input dialog to the active ImGui InputText. Must be
 * called on the GL/ImGui thread, between frames.
 */
inline void ApplyPendingTextInput() {
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (ctx != nullptr && ctx->InputEventsQueue.Size > 0) {
        // Wait until any queued input events from the previous frame finish draining
        // before applying the next edit, selection, or commit.
        pthread_mutex_lock(&g_TextInputMutex);
        bool onlyCancel = g_CancelTextInput;
        pthread_mutex_unlock(&g_TextInputMutex);
        if (!onlyCancel) {
            return;
        }
    }

    TextEditOp op;
    bool hasOp = false;
    bool hasSel = false;
    int selStart = 0;
    int selEnd = 0;
    bool commit = false;
    bool cancel = false;

    pthread_mutex_lock(&g_TextInputMutex);
    if (g_CancelTextInput) {
        cancel = true;
        g_CancelTextInput = false;
        g_CommitTextInput = false;
        g_HasPendingSelection = false;
        g_PendingEdits.clear();
    } else if (!g_PendingEdits.empty()) {
        op = g_PendingEdits.front();
        g_PendingEdits.pop_front();
        hasOp = true;
    } else if (g_HasPendingSelection) {
        selStart = g_PendingSelStart;
        selEnd = g_PendingSelEnd;
        g_HasPendingSelection = false;
        hasSel = true;
    } else if (g_CommitTextInput) {
        commit = true;
        g_CommitTextInput = false;
    }
    pthread_mutex_unlock(&g_TextInputMutex);

    if (!hasOp && !hasSel && !commit && !cancel)
        return;

    ImGuiInputTextState* state = ImGui::GetInputTextState(ImGui::GetActiveID());
    if (state == nullptr)
        return;

    if (cancel) {
        if ((state->Flags & ImGuiInputTextFlags_ReadOnly) == 0
                && state->TextToRevertTo.Size > 0
                && state->TextToRevertTo.Data != nullptr) {
            int origLen = state->TextToRevertTo.Size - 1;
            if (state->TextA.Size < origLen + 1)
                state->TextA.resize(origLen + 1);
            memcpy(state->TextA.Data, state->TextToRevertTo.Data, (size_t)origLen + 1);
            state->TextLen = origLen;
            state->EditedBefore = true;
        }
        ImGui::ClearActiveID();
        return;
    }

    if (hasOp) {
        if ((state->Flags & ImGuiInputTextFlags_ReadOnly) == 0) {
            int delStart = ClampUtf8Offset(state->TextA.Data, state->TextLen, op.delStart, false);
            int delEnd = ClampUtf8Offset(state->TextA.Data, state->TextLen, delStart + op.delLen, true);
            int delLen = delEnd - delStart;
            if (delLen > 0 && state->TextA.Data != nullptr) {
                memmove(state->TextA.Data + delStart,
                        state->TextA.Data + delStart + delLen,
                        (size_t)(state->TextLen - delStart - delLen + 1));
                state->TextLen -= delLen;
                state->EditedBefore = true;
                state->EditedThisFrame = true;
            }
            state->SetSelection(delStart, delStart);
            state->CursorAnimReset();
            state->CursorFollow = true;

            if (!op.insertText.empty()) {
                // Feed inserted characters through ImGui's input queue so all
                // InputTextFlags filters and CallbackCharFilter callbacks run.
                ImGui::GetIO().AddInputCharactersUTF8(op.insertText.c_str());
            }
        }
        g_ProcessedInputSeq = op.seq;
    }

    if (hasSel) {
        int s0 = ClampUtf8Offset(state->TextA.Data, state->TextLen, selStart, false);
        int s1 = ClampUtf8Offset(state->TextA.Data, state->TextLen, selEnd, false);
        state->SetSelection(s0, s1);
        state->CursorAnimReset();
        state->CursorFollow = true;
    }

    if (commit) {
        const bool isMultiline = (state->Flags & ImGuiInputTextFlags_Multiline) != 0;
        const bool wantsEnterSignal = (state->Flags & (ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_TempInput)) != 0;
        if (!isMultiline && wantsEnterSignal) {
            ImGuiIO& io = ImGui::GetIO();
            io.AddKeyEvent(ImGuiKey_Enter, true);
            io.AddKeyEvent(ImGuiKey_Enter, false);
        } else {
            // Deactivates the field; InputTextDeactivateHook writes TextA back
            // into the caller's buffer on deactivation.
            ImGui::ClearActiveID();
        }
    }
}

/*
 * Publishes the text, cursor, and flags of the currently focused InputText so
 * the Java dialog can configure, pre-fill, and sync its EditText.
 */
inline void UpdateTextInputSnapshot() {
    std::string text;
    int cursor = 0;
    int flags = 0;
    bool valid = false;

    if (ImGui::GetIO().WantTextInput) {
        ImGuiInputTextState* state = ImGui::GetInputTextState(ImGui::GetActiveID());
        if (state != nullptr) {
            const char* current = state->GetText();
            text = (current != nullptr) ? current : "";
            cursor = state->GetCursorPos();
            if ((state->Flags & ImGuiInputTextFlags_Multiline) != 0) {
                flags |= kInputFlagMultiline;
            }
            if ((state->Flags & ImGuiInputTextFlags_Password) != 0) {
                flags |= kInputFlagPassword;
            }
            if ((state->Flags & ImGuiInputTextFlags_CharsUppercase) != 0) {
                flags |= kInputFlagUppercase;
            }
            valid = true;
        }
    }

    ImGuiContext* ctx = ImGui::GetCurrentContext();
    const bool queueDrained = (ctx == nullptr || ctx->InputEventsQueue.Size == 0);

    pthread_mutex_lock(&g_TextInputMutex);
    g_TextInputSnapshot = text;
    g_TextInputCursorSnapshot = cursor;
    g_TextInputFlagsSnapshot = flags;
    g_TextInputSnapshotValid = valid;
    if (!valid) {
        g_PendingEdits.clear();
        g_ProcessedInputSeq = 0;
        g_HasPendingSelection = false;
        g_LatestAckSeq.store(0);
    } else if (queueDrained) {
        g_LatestAckSeq.store(g_ProcessedInputSeq);
    }
    pthread_mutex_unlock(&g_TextInputMutex);
}

// ---------------------------------------------------------------------------
// Event translation (callers hold the ImGui context mutex)
// ---------------------------------------------------------------------------
inline void OnTouch(ImGuiIO& io, int action, float x, float y, int tool_type) {
    ApplyMouseSource(io, tool_type);

    switch (action) {
        case kActionDown:
            io.AddMousePosEvent(x, y);
            io.AddMouseButtonEvent(0, true);
            break;
        case kActionMove:
            io.AddMousePosEvent(x, y);
            break;
        case kActionUp:
        case kActionCancel:
            io.AddMousePosEvent(x, y);
            io.AddMouseButtonEvent(0, false);
            io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
            break;
        default:
            break;
    }
}

inline void OnGenericMotion(ImGuiIO& io, int action, float x, float y,
                            float hScroll, float vScroll, int buttonState,
                            int tool_type) {
    ApplyMouseSource(io, tool_type);

    switch (action) {
        case kActionHoverMove:
            io.AddMousePosEvent(x, y);
            break;
        case kActionScroll:
            io.AddMouseWheelEvent(hScroll, vScroll);
            break;
        case kActionButtonPress:
        case kActionButtonRelease:
            io.AddMousePosEvent(x, y);
            io.AddMouseButtonEvent(0, (buttonState & kButtonPrimary) != 0);
            io.AddMouseButtonEvent(1, (buttonState & kButtonSecondary) != 0);
            io.AddMouseButtonEvent(2, (buttonState & kButtonTertiary) != 0);
            break;
        default:
            break;
    }
}

inline void OnKey(ImGuiIO& io, int key_code, bool down, int meta_flags) {
    io.AddKeyEvent(ImGuiMod_Shift, (meta_flags & kMetaShift) != 0);
    io.AddKeyEvent(ImGuiMod_Ctrl, (meta_flags & kMetaCtrl) != 0);
    io.AddKeyEvent(ImGuiMod_Alt, (meta_flags & kMetaAlt) != 0);

    ImGuiKey key = AndroidKeyCodeToImGuiKey(key_code);
    if (key != ImGuiKey_None) {
        io.AddKeyEvent(key, down);
    }
}

inline void OnChar(unsigned int code_point) {
    ImGui::GetIO().AddInputCharacter(code_point);
}

// ---------------------------------------------------------------------------
// Text-input accessors (callable from the Java callbacks)
// ---------------------------------------------------------------------------
inline std::string GetInputText() {
    pthread_mutex_lock(&g_TextInputMutex);
    std::string text = g_TextInputSnapshot;
    pthread_mutex_unlock(&g_TextInputMutex);
    return text;
}

inline int GetInputCursor() {
    pthread_mutex_lock(&g_TextInputMutex);
    int cursor = g_TextInputCursorSnapshot;
    pthread_mutex_unlock(&g_TextInputMutex);
    return cursor;
}

inline int GetInputFlags() {
    pthread_mutex_lock(&g_TextInputMutex);
    int flags = g_TextInputFlagsSnapshot;
    pthread_mutex_unlock(&g_TextInputMutex);
    return flags;
}

inline uint64_t GetAckInputSeq() {
    return g_LatestAckSeq.load();
}

inline void QueueTextEdit(uint64_t seq, int del_start, int del_len,
                          const std::string& insert_text) {
    pthread_mutex_lock(&g_TextInputMutex);
    g_PendingEdits.push_back(TextEditOp{seq, del_start, del_len, insert_text});
    g_HasPendingSelection = false;
    g_CancelTextInput = false;
    pthread_mutex_unlock(&g_TextInputMutex);
}

inline void SetInputSelection(int sel_start, int sel_end) {
    pthread_mutex_lock(&g_TextInputMutex);
    g_PendingSelStart = sel_start;
    g_PendingSelEnd = sel_end;
    g_HasPendingSelection = true;
    pthread_mutex_unlock(&g_TextInputMutex);
}

inline void CommitInputText() {
    pthread_mutex_lock(&g_TextInputMutex);
    g_CommitTextInput = true;
    g_CancelTextInput = false;
    pthread_mutex_unlock(&g_TextInputMutex);
}

inline void CancelInputText() {
    pthread_mutex_lock(&g_TextInputMutex);
    g_PendingEdits.clear();
    g_HasPendingSelection = false;
    g_CommitTextInput = false;
    g_CancelTextInput = true;
    pthread_mutex_unlock(&g_TextInputMutex);
}

} // namespace input_bridge
