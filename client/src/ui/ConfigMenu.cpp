#include "ui/ConfigMenu.hpp"

#include "svplus/client/CaptureEngine.hpp"
#include "svplus/client/PlaybackEngine.hpp"
#include "svplus/client/VoiceClient.hpp"
#include "samp/SampBridge.hpp"
#include "svplus/common/Logger.hpp"
#include "svplus/common/Version.hpp"
#include "platform/UpdateChecker.hpp"
#include "ui/D3D9Hook.hpp"
#include "ui/HudOverlay.hpp"
#include "util/Utf8Util.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>

namespace svplus::client::ui {
namespace {

bool equalsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

int compareIgnoreCase(std::string_view a, std::string_view b) noexcept {
    const std::size_t minLen = (std::min)(a.size(), b.size());
    for (std::size_t i = 0; i < minLen; ++i) {
        const unsigned char ca = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(a[i])));
        const unsigned char cb = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(b[i])));
        if (ca < cb) return -1;
        if (ca > cb) return 1;
    }
    if (a.size() < b.size()) return -1;
    if (a.size() > b.size()) return 1;
    return 0;
}

bool containsIgnoreCase(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (needle.size() > haystack.size()) {
        return false;
    }
    for (std::size_t i = 0; i <= haystack.size() - needle.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

void fitUtf8TextToWidthInto(std::string_view text, float maxWidth, std::string& out) {
    out.assign(text);
    if (out.empty() || ImGui::CalcTextSize(out.c_str()).x <= maxWidth) {
        return;
    }
    if (maxWidth <= 0.0f) {
        out.assign("...");
        return;
    }
    std::size_t bytes = out.size();
    while (bytes > 0) {
        const std::size_t prev = util::utf8TruncateLen(text, bytes - 1u);
        out.assign(text.substr(0, prev));
        out.append("...");
        if (ImGui::CalcTextSize(out.c_str()).x <= maxWidth || prev == 0) {
            return;
        }
        bytes = prev;
    }
    out.assign("...");
}

std::string fitUtf8TextToWidth(std::string_view text, float maxWidth) {
    std::string out;
    fitUtf8TextToWidthInto(text, maxWidth, out);
    return out;
}

struct SliderArrowResult {
    bool changedByArrow{false};
    bool changedBySlider{false};
    bool sliderActivated{false};
    bool sliderDeactivatedAfterEdit{false};
    bool anyHovered{false};
};

template <typename T>
bool renderSteppedSliderControl(const char* id,
                                T& value,
                                T minVal,
                                T maxVal,
                                T step,
                                const char* fmt,
                                float totalWidth,
                                const char* rightLabel,
                                SliderArrowResult* outResult) {
    bool changed = false;
    SliderArrowResult detail{};
    const auto& style = ImGui::GetStyle();
    const float btnW = ImGui::GetFrameHeight();
    const float sliderW = (std::max)(60.0f, totalWidth - 2.0f * (btnW + style.ItemInnerSpacing.x));

    constexpr bool kIsFloat = std::is_floating_point_v<T>;
    const double stepD = (static_cast<double>(step) > 0.0) ? static_cast<double>(step) : (kIsFloat ? 0.01 : 1.0);
    const double minD  = static_cast<double>(minVal);
    const double maxD  = static_cast<double>(maxVal);
    const int totalSteps = (std::max)(1, static_cast<int>(std::llround((maxD - minD) / stepD)));

    auto snapRaw = [&](double raw) noexcept -> T {
        const double q = minD + std::round((raw - minD) / stepD) * stepD;
        if constexpr (kIsFloat) {
            const float clamped = std::clamp(static_cast<float>(q), minVal, maxVal);
            return static_cast<float>(std::round(static_cast<double>(clamped) * 100.0) / 100.0);
        } else {
            return std::clamp(static_cast<int>(std::llround(q)), minVal, maxVal);
        }
    };
    auto valToStep = [&](T v) noexcept -> int {
        return std::clamp(static_cast<int>(std::llround((static_cast<double>(v) - minD) / stepD)), 0, totalSteps);
    };
    auto stepToVal = [&](int s) noexcept -> T {
        return snapRaw(minD + static_cast<double>(std::clamp(s, 0, totalSteps)) * stepD);
    };

    value = snapRaw(static_cast<double>(value));

    ImGui::PushID(id);
    ImGui::PushButtonRepeat(true);
    if (ImGui::ArrowButton("##dec", ImGuiDir_Left)) {
        const int nextStep = (std::max)(0, valToStep(value) - 1);
        const T next = stepToVal(nextStep);
        if (next != value) {
            value = next;
            changed = true;
            detail.changedByArrow = true;
        }
    }
    detail.anyHovered = detail.anyHovered || ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    ImGui::PopButtonRepeat();

    ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
    {
        ImGuiWindow* window = ImGui::GetCurrentWindow();
        if (window && !window->SkipItems) {
            ImGuiContext& g = *GImGui;
            const ImGuiID sliderId = window->GetID("##slider");
            const ImRect frameBb(
                window->DC.CursorPos,
                ImVec2(window->DC.CursorPos.x + sliderW,
                       window->DC.CursorPos.y + ImGui::GetFontSize() + style.FramePadding.y * 2.0f));
            ImGui::ItemSize(frameBb, style.FramePadding.y);
            if (ImGui::ItemAdd(frameBb, sliderId, &frameBb, ImGuiItemFlags_Inputable)) {
                const bool hovered = ImGui::ItemHoverable(frameBb, sliderId, g.LastItemData.ItemFlags);
                detail.anyHovered = detail.anyHovered || hovered ||
                    ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);

                bool tempInputActive = ImGui::TempInputIsActive(sliderId);
                if (!tempInputActive) {
                    const bool clicked = hovered && ImGui::IsMouseClicked(0, ImGuiInputFlags_None, sliderId);
                    const bool makeActive = (clicked || g.NavActivateId == sliderId);
                    if (makeActive && clicked) {
                        ImGui::SetKeyOwner(ImGuiKey_MouseLeft, sliderId);
                    }
                    if (makeActive && ((clicked && g.IO.KeyCtrl) ||
                        (g.NavActivateId == sliderId && (g.NavActivateFlags & ImGuiActivateFlags_PreferInput)))) {
                        tempInputActive = true;
                    }
                    if (makeActive && !tempInputActive) {
                        ImGui::SetActiveID(sliderId, window);
                        ImGui::SetFocusID(sliderId, window);
                        ImGui::FocusWindow(window);
                        g.ActiveIdUsingNavDirMask |= (1 << ImGuiDir_Left) | (1 << ImGuiDir_Right);
                    }
                }

                if (tempInputActive) {
                    double dVal = static_cast<double>(value);
                    const bool edited = ImGui::TempInputScalar(
                        frameBb, sliderId, "##slider", ImGuiDataType_Double, &dVal,
                        kIsFloat ? "%.2f" : "%.0f", nullptr, nullptr);
                    if (edited) {
                        const T next = snapRaw(dVal);
                        if (next != value) {
                            value = next;
                            changed = true;
                            detail.changedBySlider = true;
                            ImGui::MarkItemEdited(sliderId);
                        }
                    }
                } else {
                    const ImU32 frameCol = ImGui::GetColorU32(
                        g.ActiveId == sliderId ? ImGuiCol_FrameBgActive
                        : hovered ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg);
                    ImGui::RenderNavCursor(frameBb, sliderId);
                    ImGui::RenderFrame(frameBb.Min, frameBb.Max, frameCol, true, style.FrameRounding);

                    constexpr float kGrabPadding = 2.0f;
                    const float sliderSz = (frameBb.Max.x - frameBb.Min.x) - kGrabPadding * 2.0f;
                    float grabSz = kIsFloat
                        ? style.GrabMinSize
                        : (std::max)(sliderSz / (static_cast<float>(totalSteps) + 1.0f), style.GrabMinSize);
                    grabSz = (std::min)(grabSz, (std::max)(1.0f, sliderSz));
                    const float usableSz  = (std::max)(1.0f, sliderSz - grabSz);
                    const float usableMin = frameBb.Min.x + kGrabPadding + grabSz * 0.5f;
                    const float usableMax = usableMin + usableSz;

                    const int curStep = valToStep(value);
                    if (g.ActiveId == sliderId) {
                        if (g.ActiveIdSource == ImGuiInputSource_Mouse) {
                            if (!g.IO.MouseDown[0]) {
                                ImGui::ClearActiveID();
                            } else {
                                const float mouseX = g.IO.MousePos.x;
                                const int mousePx = static_cast<int>(std::lround(mouseX));
                                static ImGuiID sActiveDragId = 0;
                                static int     sLastMousePx = 0;
                                static float   sGrabOffset = 0.0f;
                                static bool    sRelativeMode = false;

                                if (g.ActiveIdIsJustActivated || sActiveDragId != sliderId) {
                                    const float grabT = static_cast<float>(curStep) / static_cast<float>(totalSteps);
                                    const float grabPos = ImLerp(usableMin, usableMax, grabT);
                                    const bool clickedGrab =
                                        (mouseX >= grabPos - grabSz * 0.5f - 1.0f) &&
                                        (mouseX <= grabPos + grabSz * 0.5f + 1.0f);
                                    sActiveDragId = sliderId;
                                    sRelativeMode = (totalSteps > static_cast<int>(std::floor(usableSz)));
                                    sGrabOffset   = (clickedGrab && !sRelativeMode && kIsFloat) ? (mouseX - grabPos) : 0.0f;
                                    sLastMousePx  = mousePx;
                                    if (!clickedGrab) {
                                        const float t = std::clamp((mouseX - usableMin) / usableSz, 0.0f, 1.0f);
                                        const int nextStep = std::clamp(
                                            static_cast<int>(std::lround(t * static_cast<float>(totalSteps))),
                                            0, totalSteps);
                                        if (nextStep != curStep) {
                                            value = stepToVal(nextStep);
                                            changed = true;
                                            detail.changedBySlider = true;
                                            ImGui::MarkItemEdited(sliderId);
                                        }
                                    }
                                } else if (sRelativeMode) {
                                    const int deltaPx = mousePx - sLastMousePx;
                                    sLastMousePx = mousePx;
                                    if (deltaPx != 0) {
                                        const int nextStep = std::clamp(curStep + deltaPx, 0, totalSteps);
                                        if (nextStep != curStep) {
                                            value = stepToVal(nextStep);
                                            changed = true;
                                            detail.changedBySlider = true;
                                            ImGui::MarkItemEdited(sliderId);
                                        }
                                    }
                                } else {
                                    const float t = std::clamp((mouseX - sGrabOffset - usableMin) / usableSz, 0.0f, 1.0f);
                                    const int nextStep = std::clamp(
                                        static_cast<int>(std::lround(t * static_cast<float>(totalSteps))),
                                        0, totalSteps);
                                    if (nextStep != curStep) {
                                        value = stepToVal(nextStep);
                                        changed = true;
                                        detail.changedBySlider = true;
                                        ImGui::MarkItemEdited(sliderId);
                                    }
                                }
                            }
                        } else if (g.ActiveIdSource == ImGuiInputSource_Keyboard ||
                                   g.ActiveIdSource == ImGuiInputSource_Gamepad) {
                            if (g.NavActivatePressedId == sliderId && !g.ActiveIdIsJustActivated) {
                                ImGui::ClearActiveID();
                            } else {
                                const float navDelta = ImGui::GetNavTweakPressedAmount(ImGuiAxis_X);
                                if (navDelta != 0.0f) {
                                    const int stepDelta = (navDelta > 0.0f) ? 1 : -1;
                                    const int nextStep = std::clamp(curStep + stepDelta, 0, totalSteps);
                                    if (nextStep != curStep) {
                                        value = stepToVal(nextStep);
                                        changed = true;
                                        detail.changedBySlider = true;
                                        ImGui::MarkItemEdited(sliderId);
                                    }
                                }
                            }
                        }
                    }

                    if (sliderSz >= 1.0f) {
                        const int drawStep = valToStep(value);
                        const float grabT = static_cast<float>(drawStep) / static_cast<float>(totalSteps);
                        const float grabPos = ImLerp(usableMin, usableMax, grabT);
                        const ImRect grabBb(
                            grabPos - grabSz * 0.5f, frameBb.Min.y + kGrabPadding,
                            grabPos + grabSz * 0.5f, frameBb.Max.y - kGrabPadding);
                        if (grabBb.Max.x > grabBb.Min.x) {
                            window->DrawList->AddRectFilled(
                                grabBb.Min, grabBb.Max,
                                ImGui::GetColorU32(g.ActiveId == sliderId ? ImGuiCol_SliderGrabActive : ImGuiCol_SliderGrab),
                                style.GrabRounding);
                        }
                    }

                    char valBuf[64]{};
                    const int len = std::snprintf(valBuf, sizeof(valBuf), fmt ? fmt : (kIsFloat ? "%.2f" : "%d"), value);
                    const char* valEnd = (len > 0) ? (valBuf + (std::min)(len, static_cast<int>(sizeof(valBuf) - 1))) : valBuf;
                    ImGui::RenderTextClipped(frameBb.Min, frameBb.Max, valBuf, valEnd, nullptr, ImVec2(0.5f, 0.5f));
                }
            }
        }
        detail.sliderActivated            = ImGui::IsItemActivated();
        detail.sliderDeactivatedAfterEdit = ImGui::IsItemDeactivatedAfterEdit();
    }

    ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
    ImGui::PushButtonRepeat(true);
    if (ImGui::ArrowButton("##inc", ImGuiDir_Right)) {
        const int nextStep = (std::min)(totalSteps, valToStep(value) + 1);
        const T next = stepToVal(nextStep);
        if (next != value) {
            value = next;
            changed = true;
            detail.changedByArrow = true;
        }
    }
    detail.anyHovered = detail.anyHovered || ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    ImGui::PopButtonRepeat();

    if (rightLabel && rightLabel[0] != '\0') {
        ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
        ImGui::TextUnformatted(rightLabel);
        detail.anyHovered = detail.anyHovered || ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    }
    ImGui::PopID();
    if (outResult) {
        *outResult = detail;
    }
    return changed;
}

bool sliderFloatWithArrows(const char* id,
                           float& value,
                           float minVal,
                           float maxVal,
                           float step,
                           const char* fmt,
                           float totalWidth,
                           const char* rightLabel = nullptr,
                           SliderArrowResult* outResult = nullptr) {
    return renderSteppedSliderControl<float>(id, value, minVal, maxVal, step, fmt, totalWidth, rightLabel, outResult);
}

bool sliderIntWithArrows(const char* id,
                         int& value,
                         int minVal,
                         int maxVal,
                         int step,
                         const char* fmt,
                         float totalWidth,
                         const char* rightLabel = nullptr,
                         SliderArrowResult* outResult = nullptr) {
    return renderSteppedSliderControl<int>(id, value, minVal, maxVal, step, fmt, totalWidth, rightLabel, outResult);
}

struct BrandHeaderMetrics {
    ImVec2 size{0.0f, 28.0f};
    float  titleBaseline{0.0f};
};

BrandHeaderMetrics drawBrandHeader(ImDrawList* dl, ImVec2 origin, ImFont* titleFont, ImFont* badgeFont, bool talking) noexcept {
    constexpr float kBrandHeight = 28.0f;
    const ImU32 kColTop    = IM_COL32(0xFF, 0xE0, 0x8A, 255);
    const ImU32 kColBot    = IM_COL32(0xD4, 0xF0, 0x6A, 255);
    const ImU32 kColShadow = IM_COL32(0x00, 0x00, 0x00, 153);
    const ImU32 kColPillBg = IM_COL32(0xD4, 0xF0, 0x6A, 255);
    const ImU32 kColPillFg = IM_COL32(0x1E, 0x1E, 0x1E, 255);

    ImFont* bodyFont = ImGui::GetFont();
    const float bodySize = ImGui::GetFontSize();
    const float fallbackBaseline = origin.y + kBrandHeight * 0.5f +
        (bodyFont ? (bodyFont->Ascent * (bodySize / bodyFont->FontSize) * 0.5f) : (bodySize * 0.4f));

    char verText[32]{};
    std::snprintf(verText, sizeof(verText), "v%s", svplus::version::kString);
    ImFont* smallFont = badgeFont ? badgeFont : bodyFont;
    const float smallPx = badgeFont ? badgeFont->FontSize : std::max(11.5f, (bodyFont ? bodyFont->FontSize : 17.0f) * 0.72f);
    const ImU32 verCol = ImGui::GetColorU32(ImGuiCol_TextDisabled);

    constexpr const char* kBrandName = "SampVoice";
    const float titlePx = titleFont ? titleFont->FontSize : (bodyFont ? bodyFont->FontSize : 17.0f);
    const ImVec2 titleSz = titleFont
        ? titleFont->CalcTextSizeA(titlePx, FLT_MAX, 0.0f, kBrandName)
        : ImGui::CalcTextSize("SampVoice Plus");
    const float brandH = std::max(kBrandHeight, titleSz.y);

    // 1. Equalizer sound bars on the left (centered inside brandH)
    float x = origin.x;
    const float baseHeights[3] = {12.0f, 22.0f, 16.0f};
    constexpr float barW = 4.5f;
    constexpr float barGap = 3.0f;
    const double t = talking ? ImGui::GetTime() : 0.0;

    for (int i = 0; i < 3; ++i) {
        float h = baseHeights[i];
        if (talking) {
            const float wave = 0.68f + 0.32f * std::sin(static_cast<float>(t) * (9.0f + i * 2.5f) + i * 1.4f);
            h = std::max(6.0f, h * wave);
        }
        const float yTop = origin.y + (brandH - h) * 0.5f;
        const float yBot = yTop + h;
        const ImU32 col = (i == 1) ? kColTop : IM_COL32(0xEC, 0xE8, 0x7A, 255);
        if (dl) {
            dl->AddRectFilled(ImVec2(x, yTop), ImVec2(x + barW, yBot), col, barW * 0.5f);
        }
        x += barW + barGap;
    }
    x += 5.0f;

    if (!titleFont) {
        char fallback[96]{};
        std::snprintf(fallback, sizeof(fallback), "SampVoice Plus %s", verText);
        const ImVec2 sz = ImGui::CalcTextSize(fallback);
        const float fbY = origin.y + (brandH - sz.y) * 0.5f;
        const float fbBaseline = fbY + (bodyFont ? bodyFont->Ascent * (bodySize / bodyFont->FontSize) : bodySize * 0.8f);
        if (dl) {
            dl->AddText(ImVec2(x, fbY), kColTop, fallback);
        }
        return {ImVec2((x - origin.x) + sz.x, std::max(brandH, sz.y)), fbBaseline};
    }

    // 2. "SampVoice" in Noto Sans Black with drop shadow + vertical gradient (never extends above origin.y)
    const float titleY = origin.y + (brandH - titleSz.y) * 0.5f;
    const ImVec2 titlePos(x, titleY);

    if (dl) {
        dl->AddText(titleFont, titlePx, ImVec2(titlePos.x + 1.5f, titlePos.y + 1.5f), kColShadow, kBrandName);
        const int vertStart = dl->VtxBuffer.Size;
        dl->AddText(titleFont, titlePx, titlePos, IM_COL32_WHITE, kBrandName);
        const int vertEnd = dl->VtxBuffer.Size;
        ImGui::ShadeVertsLinearColorGradientKeepAlpha(
            dl, vertStart, vertEnd,
            titlePos, ImVec2(titlePos.x, titlePos.y + titleSz.y),
            kColTop, kColBot);
    }
    x += titleSz.x + 8.0f;

    // 3. "PLUS" pill badge using crisp 12 px badgeFont, baseline-aligned with "SampVoice"
    constexpr const char* kPillText = "PLUS";
    const ImVec2 pillTextSz = smallFont->CalcTextSizeA(smallPx, FLT_MAX, 0.0f, kPillText);
    const float titleBaseline = titleY + titleFont->Ascent * (titlePx / titleFont->FontSize);
    const float smallAscent = smallFont->Ascent * (smallPx / smallFont->FontSize);

    const float pillPadX = 7.0f;
    const float pillPadY = 2.5f;
    const float pillW = pillTextSz.x + pillPadX * 2.0f;
    const float pillH = pillTextSz.y + pillPadY * 2.0f;
    const float pillTextY = titleBaseline - smallAscent;
    const float pillY = pillTextY - pillPadY;

    if (dl) {
        dl->AddRectFilled(ImVec2(x, pillY), ImVec2(x + pillW, pillY + pillH), kColPillBg, pillH * 0.5f);
        dl->AddText(smallFont, smallPx, ImVec2(x + pillPadX, pillTextY), kColPillFg, kPillText);
    }
    x += pillW + 7.0f;

    // 4. Version tag ("v1.x.x") using crisp 12 px badgeFont, baseline-aligned
    const ImVec2 verSz = smallFont->CalcTextSizeA(smallPx, FLT_MAX, 0.0f, verText);
    if (dl) {
        dl->AddText(smallFont, smallPx, ImVec2(x, titleBaseline - smallAscent), verCol, verText);
    }
    x += verSz.x;

    return {ImVec2(x - origin.x, brandH), dl ? titleBaseline : fallbackBaseline};
}

constexpr float kOverheadOpacityPreviewPx = 32.0f;

// Moves the cursor so the next preview item (height boxH) is vertically centred on a control
// row; minTopY keeps it from rising above the controls it belongs to.
void beginRowAlignedPreview(float x, float rowCenterY, float boxH, float minTopY) noexcept {
    ImGui::SetCursorScreenPos(ImVec2(x, (std::max)(minTopY, std::round(rowCenterY - boxH * 0.5f))));
}

// Resumes normal flow below both the controls and their row-aligned previews. The empty item
// closes the row exactly like a SameLine row would (bottom + ItemSpacing.y) and keeps the
// enclosing group from growing by the trailing spacing.
void endRowAlignedPreviews(float leftX, float bottomY) noexcept {
    ImGui::SetCursorScreenPos(ImVec2(leftX, bottomY));
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
}

void drawOverheadPreviewBox(ImTextureID speakerTex, int opacityPct, float uiAlpha, bool drawGfx) noexcept {
    const float boxSize = kOverheadOpacityPreviewPx;
    ImGui::Dummy(ImVec2(boxSize, boxSize));
    if (!drawGfx) {
        return;
    }
    const ImVec2 pMin = ImGui::GetItemRectMin();
    const ImVec2 pMax = ImGui::GetItemRectMax();
    const ImVec2 center((pMin.x + pMax.x) * 0.5f, (pMin.y + pMax.y) * 0.5f);
    ImDrawList* draw = ImGui::GetWindowDrawList();

    const int boxAlpha = static_cast<int>(std::lround(255.0f * uiAlpha));
    draw->AddRectFilled(pMin, pMax, IM_COL32(237, 239, 243, boxAlpha), 4.0f);
    draw->AddRect(pMin, pMax, IM_COL32(180, 186, 196, boxAlpha), 4.0f, 0, 1.0f);

    const float slotSize = 22.0f;
    float iconHalf = slotSize * 0.5f;
    const int bgOpacity = std::clamp(opacityPct, 0, 100);
    if (bgOpacity > 0) {
        const float discRadius  = 0.62f * slotSize;
        const int   discAlpha   = static_cast<int>(std::lround(((255 * bgOpacity + 50) / 100) * uiAlpha));
        const int   borderAlpha = static_cast<int>(std::lround((((255 * bgOpacity + 50) / 100) * 40 + 50) / 100 * uiAlpha));
        iconHalf = 0.78f * discRadius;
        draw->AddCircleFilled(center, discRadius, IM_COL32(30, 30, 30, discAlpha), 24);
        draw->AddCircle(center, discRadius, IM_COL32(0, 0, 0, borderAlpha), 24, 1.0f);
    }
    if (speakerTex) {
        const int iconAlpha = static_cast<int>(std::lround(255.0f * uiAlpha));
        draw->AddImage(
            speakerTex,
            ImVec2(center.x - iconHalf, center.y - iconHalf),
            ImVec2(center.x + iconHalf, center.y + iconHalf),
            ImVec2(0.0f, 0.0f),
            ImVec2(1.0f, 1.0f),
            IM_COL32(255, 255, 255, iconAlpha));
    }
}

void drawRealSizeIconPreview(ImTextureID tex, float sizePx, float maxBoxSizePx, float uiAlpha, bool drawGfx) noexcept {
    const float maxBox = std::clamp(maxBoxSizePx, 10.0f, 128.0f);
    const float clamped = std::clamp(sizePx, 10.0f, maxBox);
    ImGui::Dummy(ImVec2(maxBox, maxBox));
    if (!drawGfx || !tex) {
        return;
    }
    const ImVec2 bMin = ImGui::GetItemRectMin();
    const ImVec2 bMax = ImGui::GetItemRectMax();
    const ImVec2 center((bMin.x + bMax.x) * 0.5f, (bMin.y + bMax.y) * 0.5f);
    const float half = clamped * 0.5f;
    const int alpha = static_cast<int>(std::lround(255.0f * uiAlpha));
    ImGui::GetWindowDrawList()->AddImage(
        tex,
        ImVec2(center.x - half, center.y - half),
        ImVec2(center.x + half, center.y + half),
        ImVec2(0.0f, 0.0f),
        ImVec2(1.0f, 1.0f),
        IM_COL32(255, 255, 255, alpha));
}

void placeRightOnSameLine(float spanWidth, float itemWidth) noexcept {
    const auto& style = ImGui::GetStyle();
    const float prevEndScreen   = ImGui::GetItemRectMax().x;
    const float lineRightScreen = ImGui::GetWindowPos().x + ImGui::GetCursorStartPos().x + spanWidth;
    const float extraSpacing    = (std::max)(style.ItemSpacing.x, lineRightScreen - prevEndScreen - itemWidth);
    ImGui::SameLine(0.0f, extraSpacing);
}

enum MenuResizeSide : int {
    kResizeSideLeft   = 1 << 0,
    kResizeSideRight  = 1 << 1,
    kResizeSideTop    = 1 << 2,
    kResizeSideBottom = 1 << 3,
};

struct MenuSizeConstraintData {
    float minW{0.0f};
    float wideW{0.0f};
    float minNarrowH{0.0f};
    float minWideH{0.0f};
    float maxW{0.0f};
    float maxH{0.0f};
    float screenW{0.0f};
    float screenH{0.0f};
    int   resizeSides{0}; // MenuResizeSide bits of the edges the user is dragging right now
};

void menuSizeConstraintCallback(ImGuiSizeCallbackData* data) {
    if (!data || !data->UserData) {
        return;
    }
    const auto* c = static_cast<const MenuSizeConstraintData*>(data->UserData);
    // A dragged edge stops at the screen edge. Pushing the window back inside during a resize
    // would move the opposite edge too, and the next frame's resize would then grow it again.
    float maxW = c->maxW;
    float maxH = c->maxH;
    if (c->resizeSides & kResizeSideRight) {
        maxW = (std::min)(maxW, c->screenW - data->Pos.x);
    }
    if (c->resizeSides & kResizeSideLeft) {
        maxW = (std::min)(maxW, data->Pos.x + data->CurrentSize.x);
    }
    if (c->resizeSides & kResizeSideBottom) {
        maxH = (std::min)(maxH, c->screenH - data->Pos.y);
    }
    if (c->resizeSides & kResizeSideTop) {
        maxH = (std::min)(maxH, data->Pos.y + data->CurrentSize.y);
    }
    data->DesiredSize.x = std::clamp(data->DesiredSize.x, c->minW, (std::max)(c->minW, maxW));
    const float minH = (data->DesiredSize.x + 0.5f >= c->wideW) ? c->minWideH : c->minNarrowH;
    data->DesiredSize.y = std::clamp(data->DesiredSize.y, minH, (std::max)(minH, maxH));
}

// Edges of the menu window the user is dragging (border or corner grip), as MenuResizeSide bits.
int heldResizeSides(ImGuiWindow* win) noexcept {
    if (!win) {
        return 0;
    }
    switch (win->ResizeBorderHeld) {
        case ImGuiDir_Left:  return kResizeSideLeft;
        case ImGuiDir_Right: return kResizeSideRight;
        case ImGuiDir_Up:    return kResizeSideTop;
        case ImGuiDir_Down:  return kResizeSideBottom;
        default: break;
    }
    const ImGuiID activeId = ImGui::GetActiveID();
    if (activeId == 0) {
        return 0;
    }
    // Same order as ImGui's resize grips: lower-right, lower-left, upper-left, upper-right.
    constexpr int kCornerSides[4] = {
        kResizeSideRight | kResizeSideBottom,
        kResizeSideLeft | kResizeSideBottom,
        kResizeSideLeft | kResizeSideTop,
        kResizeSideRight | kResizeSideTop,
    };
    for (int corner = 0; corner < 4; ++corner) {
        if (ImGui::GetWindowResizeCornerID(win, corner) == activeId) {
            return kCornerSides[corner];
        }
    }
    for (int border = 0; border < 4; ++border) {
        if (ImGui::GetWindowResizeBorderID(win, static_cast<ImGuiDir>(border)) == activeId) {
            constexpr int kBorderSides[4] = {kResizeSideLeft, kResizeSideRight, kResizeSideTop, kResizeSideBottom};
            return kBorderSides[border];
        }
    }
    return 0;
}

bool isActivelyResizingWindow(ImGuiWindow* win) noexcept {
    if (!win) {
        return false;
    }
    if (win->ResizeBorderHeld != -1) {
        return true;
    }
    const ImGuiID activeId = ImGui::GetActiveID();
    if (activeId == 0) {
        return false;
    }
    for (int corner = 0; corner < 4; ++corner) {
        if (ImGui::GetWindowResizeCornerID(win, corner) == activeId) {
            return true;
        }
    }
    for (int border = 0; border < 4; ++border) {
        if (ImGui::GetWindowResizeBorderID(win, static_cast<ImGuiDir>(border)) == activeId) {
            return true;
        }
    }
    return false;
}

/// Tooltip for long help texts, wrapped to a readable width.
void setWrappedTooltip(const char* text) {
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

} // namespace

ConfigMenu& ConfigMenu::instance() noexcept {
    static auto* inst = new ConfigMenu();
    return *inst;
}

void ConfigMenu::setOpen(bool open) noexcept {
    if (open != open_) {
        SVPLUS_LOG_INF_CAT("ui", "Config menu %s", open ? "opened" : "closed");
    }
    if (open && !open_) {
        applyingOpeningLayout_ = true;
        safetyBoostW_          = 0.0f;
        safetyBoostH_          = 0.0f;
        settledSameSizeFrames_ = 0;
        prevObservedWinSize_   = ImVec2(0.0f, 0.0f);
        prevObservedWinPos_    = ImVec2(0.0f, 0.0f);
        pendingCondRemeasure_  = false;
        loggedOverflowWarn_    = {};
    }
    open_ = open;
    if (!open) {
        anyPopupOpenLastFrame_ = false;
        textInputActiveLastFrame_ = false;
        closePopupOnNextFrame_ = false;
        volDragActive_         = false;
        capturingHotkey_ = false;
        capturingDeafenHotkey_ = false;
        deafenHotkeyMenuConflict_ = false;
        auto& capture = audio::CaptureEngine::instance();
        capture.cancelVadCalibration(); // it never keeps the voice key away after the menu is gone
        calResultKind_ = 0;
        if (capture.isMicMonitorEnabled()) {
            capture.setMicMonitorEnabled(false, "menu_closed");
        }
    }
}

bool isNeverConsumedSystemMessage(UINT msg, WPARAM wParam) noexcept {
    switch (msg) {
        case WM_SYSCOMMAND:
        case WM_ACTIVATE:
        case WM_ACTIVATEAPP:
        case WM_NCACTIVATE:
        case WM_KILLFOCUS:
        case WM_SETFOCUS:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
        case WM_SYSCHAR:
            return true;
        case WM_KEYDOWN:
        case WM_KEYUP:
            return (wParam == VK_LWIN || wParam == VK_RWIN);
        default:
            return false;
    }
}

bool isMenuUiInputMessage(UINT msg) noexcept {
    switch (msg) {
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_CHAR:
        case WM_MOUSEMOVE:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
        case WM_XBUTTONDBLCLK:
            return true;
        default:
            return false;
    }
}

bool ConfigMenu::handleWindowMessage(UINT msg, WPARAM wParam, LPARAM lParam,
                                     config::ClientConfig& cfg,
                                     bool chatOrGameMenuOpen,
                                     bool& outConfigDirty) {
    if (isNeverConsumedSystemMessage(msg, wParam)) {
        const bool lostFocus =
            (msg == WM_KILLFOCUS) ||
            (msg == WM_ACTIVATEAPP && wParam == FALSE) ||
            (msg == WM_ACTIVATE && LOWORD(wParam) == WA_INACTIVE);
        if (lostFocus && open_) {
            setOpen(false);
        }
        return false;
    }

    std::uint32_t pressedVk = 0;
    bool isKeyDownEvent = false;
    const bool capturingAny = capturingHotkey_ || capturingDeafenHotkey_;

    if (msg == WM_KEYDOWN) {
        if ((lParam & (1 << 30)) == 0) {
            pressedVk = static_cast<std::uint32_t>(wParam);
            isKeyDownEvent = true;
        }
    } else if (msg == WM_MBUTTONDOWN) {
        if (capturingAny || (!chatOrGameMenuOpen && (cfg.menuHotkey == VK_MBUTTON || cfg.deafenHotkey == VK_MBUTTON))) {
            pressedVk = VK_MBUTTON;
            isKeyDownEvent = true;
        }
    } else if (msg == WM_XBUTTONDOWN) {
        const std::uint32_t xvk = (GET_XBUTTON_WPARAM(wParam) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
        if (capturingAny || (!chatOrGameMenuOpen && (cfg.menuHotkey == xvk || cfg.deafenHotkey == xvk))) {
            pressedVk = xvk;
            isKeyDownEvent = true;
        }
    }

    if (capturingHotkey_ && isKeyDownEvent && pressedVk != 0) {
        capturingHotkey_ = false;
        if (pressedVk != VK_ESCAPE) {
            cfg.menuHotkey = pressedVk;
            if (cfg.deafenHotkey == cfg.menuHotkey) {
                cfg.deafenHotkey = 0;
                SVPLUS_LOG_INF_CAT("config", "Cleared deafen_hotkey after binding menu_hotkey to same key 0x%02X",
                                   static_cast<unsigned>(pressedVk));
            }
            outConfigDirty = true;
        }
        return true;
    }

    if (capturingDeafenHotkey_ && isKeyDownEvent && pressedVk != 0) {
        capturingDeafenHotkey_ = false;
        if (pressedVk != VK_ESCAPE) {
            if (pressedVk == cfg.menuHotkey) {
                deafenHotkeyMenuConflict_ = true;
                SVPLUS_LOG_WRN_CAT("ui", "Rejected deafen hotkey 0x%02X (conflicts with menu hotkey)",
                                   static_cast<unsigned>(pressedVk));
            } else {
                deafenHotkeyMenuConflict_ = false;
                if (cfg.deafenHotkey != pressedVk) {
                    cfg.deafenHotkey = pressedVk;
                    outConfigDirty = true;
                }
            }
        }
        return true;
    }

    if (isKeyDownEvent && cfg.deafenHotkey != 0 && pressedVk == cfg.deafenHotkey && !chatOrGameMenuOpen) {
        auto& playback = audio::PlaybackEngine::instance();
        playback.setDeafened(!playback.isDeafened(), "hotkey");
        return true;
    }

    if (isKeyDownEvent && pressedVk == cfg.menuHotkey && !chatOrGameMenuOpen) {
        setOpen(!open_);
        return true;
    }

    // Chat or a dialog open over the menu gets the keyboard (ESC closes it first), unless a text field of
    // the menu is being edited.
    const bool menuTyping = ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().WantTextInput;
    const bool keysToGame = open_ && chatOrGameMenuOpen && !menuTyping;

    if (open_ && isKeyDownEvent && pressedVk == VK_ESCAPE && !keysToGame) {
        const bool popupOpen =
            anyPopupOpenLastFrame_ ||
            (ImGui::GetCurrentContext() != nullptr && GImGui != nullptr && GImGui->OpenPopupStack.Size > 0);
        if (popupOpen) {
            closePopupOnNextFrame_ = true;
            return true;
        }
        setOpen(false);
        return true;
    }

    if (keysToGame && (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR)) {
        return false;
    }
    return open_ && isMenuUiInputMessage(msg);
}

bool ConfigMenu::shouldAnimateBrandHeader(const BrandAnimationInputs& in) noexcept {
    if (in.measuring) {
        return false;
    }
    if (in.transmitting) {
        return true;
    }
    if (in.deafened || !in.soundEnable || in.soundVolume <= 0 || in.listenerDisabled || !in.speakers) {
        return false;
    }
    for (const auto& sp : *in.speakers) {
        if (!sp.blocked) {
            return true;
        }
    }
    return false;
}

void ConfigMenu::renderChromeHeader(const config::ClientConfig& cfg,
                                    Localization& loc,
                                    MenuLayout& layout) const {
    const auto& io = ImGui::GetIO();
    const ImVec2 brandOrigin = ImGui::GetCursorScreenPos();
    const auto& voiceClient = net::VoiceClient::instance();
    const auto speakersSnap = layout.measuring()
        ? nullptr
        : audio::PlaybackEngine::instance().activeSpeakersSnapshot();
    const bool isTalkingOrListening = shouldAnimateBrandHeader(BrandAnimationInputs{
        layout.measuring(),
        audio::CaptureEngine::instance().isTransmitting(),
        audio::PlaybackEngine::instance().isDeafened(),
        cfg.soundEnable,
        cfg.soundVolume,
        voiceClient.isListenerDisabled(),
        speakersSnap.get()
    });
    ImFont* titleFnt = D3D9Hook::instance().titleFont();
    ImFont* badgeFnt = D3D9Hook::instance().badgeFont();
    if (!titleFnt && io.Fonts && io.Fonts->Fonts.Size >= 3) {
        titleFnt = io.Fonts->Fonts[1];
        badgeFnt = io.Fonts->Fonts[2];
    }
    const BrandHeaderMetrics brand = drawBrandHeader(
        layout.measuring() ? nullptr : ImGui::GetWindowDrawList(),
        brandOrigin,
        titleFnt,
        badgeFnt,
        isTalkingOrListening);
    ImGui::Dummy(brand.size);
    ImGui::SameLine(0.0f, 18.0f);

    const auto& samp        = samp::SampBridge::instance();
    const bool connected    = voiceClient.isVoiceConnected();

    ImFont* bodyFnt = ImGui::GetFont();
    const float bodyPx = ImGui::GetFontSize();
    const float bodyAscent = bodyFnt
        ? (bodyFnt->Ascent * (bodyPx / bodyFnt->FontSize))
        : (bodyPx * 0.8f);
    const float groupTopY = ImGui::GetCursorScreenPos().y;
    const float textVertOffset = (std::max)(0.0f, brand.titleBaseline - bodyAscent - groupTopY);

    // The voice protocol (v11 legacy / v12 Plus) is only logged: next to the SA-MP version it read
    // like part of the SA-MP version.
    char actualVer[160]{};
    if (connected && voiceClient.rttMs() >= 0.0f) {
        std::snprintf(actualVer, sizeof(actualVer), "%s: %s  |  %s: %.0f ms",
                      loc.tr(TextKey::StatusSampVersion),
                      samp.versionName(),
                      loc.tr(TextKey::StatusRttMs),
                      voiceClient.rttMs());
    } else {
        std::snprintf(actualVer, sizeof(actualVer), "%s: %s",
                      loc.tr(TextKey::StatusSampVersion),
                      samp.versionName());
    }
    char longestVer[160]{};
    std::snprintf(longestVer, sizeof(longestVer), "%s: 0.3.7-R4-2  |  %s: 999 ms",
                  loc.tr(TextKey::StatusSampVersion),
                  loc.tr(TextKey::StatusRttMs));

    ImGui::BeginGroup();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + textVertOffset);
    ImGui::TextDisabled("%s", layout.longestText(actualVer, {actualVer, longestVer}));
    ImGui::EndGroup();

    // A newer release: the notice goes right-aligned on this row when it fits (no extra height), else
    // the footer shows it in place of the hint.
    updateNoticeInHeader_ = false;
    if (!layout.measuring() && platform::UpdateChecker::instance().updateAvailable()) {
        const float rowEndX  = ImGui::GetItemRectMax().x;
        const ImVec2 after   = ImGui::GetCursorScreenPos();
        const float rightX   = after.x + ImGui::GetContentRegionAvail().x;
        const float noticeW  = updateNoticeWidth(loc);
        const auto& st       = ImGui::GetStyle();
        if (rightX - rowEndX >= noticeW + 24.0f) {
            float y = groupTopY + textVertOffset - st.FramePadding.y;
            y = (std::min)(y, after.y - st.ItemSpacing.y - ImGui::GetFrameHeight());
            y = (std::max)(y, brandOrigin.y);
            ImGui::SetCursorScreenPos(ImVec2(rightX - noticeW, y));
            drawUpdateNotice(loc);
            ImGui::SetCursorScreenPos(after);
            updateNoticeInHeader_ = true;
        }
    }

    ImGui::Separator();

    {
        using VDS = net::VoiceDiagnosticState;
        const VDS diag = voiceClient.diagnosticState();
        ImVec4 diagCol(0.75f, 0.78f, 0.84f, 1.0f);
        char diagBuf[256]{};
        switch (diag) {
            case VDS::ConnectedOk:
                diagCol = ImVec4(0.32f, 0.90f, 0.55f, 1.0f);
                std::snprintf(diagBuf, sizeof(diagBuf), "%s", loc.tr(TextKey::DiagConnectedOk));
                break;
            case VDS::ConnectedMicDisabled:
                diagCol = ImVec4(0.96f, 0.80f, 0.28f, 1.0f);
                std::snprintf(diagBuf, sizeof(diagBuf), "%s", loc.tr(TextKey::DiagConnectedMicDisabled));
                break;
            case VDS::ConnectedNoMic:
                diagCol = ImVec4(0.96f, 0.80f, 0.28f, 1.0f);
                std::snprintf(diagBuf, sizeof(diagBuf), "%s", loc.tr(TextKey::DiagConnectedNoMic));
                break;
            case VDS::ConnectedMuted:
                diagCol = ImVec4(0.96f, 0.80f, 0.28f, 1.0f);
                std::snprintf(diagBuf, sizeof(diagBuf), "%s", loc.tr(TextKey::DiagConnectedMuted));
                break;
            case VDS::ListenerDisabled:
                diagCol = ImVec4(0.96f, 0.80f, 0.28f, 1.0f);
                std::snprintf(diagBuf, sizeof(diagBuf), "%s", loc.tr(TextKey::DiagListenerDisabled));
                break;
            case VDS::Connecting:
                diagCol = ImVec4(0.75f, 0.78f, 0.84f, 1.0f);
                std::snprintf(diagBuf, sizeof(diagBuf), "%s", loc.tr(TextKey::DiagConnecting));
                break;
            case VDS::UdpBlocked:
                diagCol = ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
                std::snprintf(diagBuf, sizeof(diagBuf), loc.tr(TextKey::DiagUdpBlocked),
                              static_cast<unsigned>(voiceClient.serverUdpPort()));
                break;
            case VDS::NoVoiceServer:
                diagCol = ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
                std::snprintf(diagBuf, sizeof(diagBuf), "%s", loc.tr(TextKey::DiagNoVoiceServer));
                break;
            case VDS::ServerLinkLost:
                diagCol = ImVec4(0.96f, 0.80f, 0.28f, 1.0f);
                std::snprintf(diagBuf, sizeof(diagBuf), "%s", loc.tr(TextKey::DiagServerLinkLost));
                break;
            case VDS::Idle:
            default:
                diagCol = ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
                std::snprintf(diagBuf, sizeof(diagBuf), "%s", loc.tr(TextKey::DiagIdle));
                break;
        }
        char udpBlockedMax[256]{};
        std::snprintf(udpBlockedMax, sizeof(udpBlockedMax), loc.tr(TextKey::DiagUdpBlocked), 65535u);
        const char* statusText = layout.longestText(
            diagBuf,
            {
                loc.tr(TextKey::DiagConnectedOk),
                loc.tr(TextKey::DiagConnectedMicDisabled),
                loc.tr(TextKey::DiagConnectedNoMic),
                loc.tr(TextKey::DiagConnectedMuted),
                loc.tr(TextKey::DiagListenerDisabled),
                loc.tr(TextKey::DiagConnecting),
                udpBlockedMax,
                loc.tr(TextKey::DiagNoVoiceServer),
                loc.tr(TextKey::DiagIdle),
                loc.tr(TextKey::DiagServerLinkLost),
            });

        ImGui::TextColored(ImVec4(1.0f, 1.0f, 1.0f, 1.0f), "%s", loc.tr(TextKey::StatusLabel));
        ImGui::SameLine(0.0f, 6.0f);
        ImGui::TextColored(diagCol, "%s", statusText);
    }

    const bool hasConflict = audio::CaptureEngine::instance().hasKeyConflict();
    if (layout.visible(hasConflict)) {
        const std::string actualVk = config::formatVirtualKeyName(
            hasConflict ? audio::CaptureEngine::instance().conflictingKey() : 0x7Au);
        const char* vkText = layout.longestText(
            actualVk.c_str(),
            {"Mouse Mid", "Backspace", "CapsLock", "PageDown", "Key 0xFF"});
        ImGui::TextColored(
            ImVec4(1.0f, 0.35f, 0.30f, 1.0f),
            loc.tr(TextKey::HotkeyConflictWarning),
            vkText);
    }
}

float ConfigMenu::updateNoticeWidth(Localization& loc) const {
    const auto& st = ImGui::GetStyle();
    const auto& updater = platform::UpdateChecker::instance();
    char text[160];
    std::snprintf(text, sizeof(text), loc.tr(TextKey::UpdateAvailableFmt), updater.latestVersion().c_str());
    const float textW = ImGui::CalcTextSize(updater.openFailed() ? loc.tr(TextKey::UpdateOpenFailed) : text).x;
    const float downloadW = ImGui::CalcTextSize(loc.tr(TextKey::UpdateDownload)).x + st.FramePadding.x * 2.0f;
    const float copyW = (std::max)(ImGui::CalcTextSize(loc.tr(TextKey::UpdateCopyLink)).x,
                                   ImGui::CalcTextSize(loc.tr(TextKey::UpdateLinkCopied)).x) +
                        st.FramePadding.x * 2.0f;
    return textW + 8.0f + downloadW + 6.0f + copyW;
}

void ConfigMenu::drawUpdateNotice(Localization& loc) const {
    const auto& st = ImGui::GetStyle();
    auto& updater = platform::UpdateChecker::instance();
    char text[160];
    std::snprintf(text, sizeof(text), loc.tr(TextKey::UpdateAvailableFmt), updater.latestVersion().c_str());
    ImGui::AlignTextToFramePadding();
    if (updater.openFailed()) {
        ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.42f, 1.0f), "%s", loc.tr(TextKey::UpdateOpenFailed));
    } else {
        ImGui::TextColored(ImVec4(0.96f, 0.80f, 0.28f, 1.0f), "%s", text);
    }
    ImGui::SameLine(0.0f, 8.0f);
    if (ImGui::Button((std::string(loc.tr(TextKey::UpdateDownload)) + "###SvUpdateDownload").c_str())) {
        updater.openReleasePage(D3D9Hook::instance().gameWindowAtomic());
    }
    if (ImGui::IsItemHovered()) {
        setWrappedTooltip(loc.tr(TextKey::UpdateDownloadTip));
    }
    ImGui::SameLine(0.0f, 6.0f);
    // Same width with either label, so the row does not shift after a copy.
    const float copyW = (std::max)(ImGui::CalcTextSize(loc.tr(TextKey::UpdateCopyLink)).x,
                                   ImGui::CalcTextSize(loc.tr(TextKey::UpdateLinkCopied)).x) +
                        st.FramePadding.x * 2.0f;
    const bool copied = ImGui::GetTime() < linkCopiedUntil_;
    const char* copyLbl = copied ? loc.tr(TextKey::UpdateLinkCopied) : loc.tr(TextKey::UpdateCopyLink);
    if (ImGui::Button((std::string(copyLbl) + "###SvUpdateCopy").c_str(), ImVec2(copyW, 0.0f))) {
        ImGui::SetClipboardText(platform::UpdateChecker::kReleasePageUrl);
        linkCopiedUntil_ = ImGui::GetTime() + 2.5;
        SVPLUS_LOG_INF_CAT("update", "Copied the release page link to the clipboard");
    }
    if (ImGui::IsItemHovered()) {
        setWrappedTooltip(loc.tr(TextKey::UpdateCopyTip));
    }
}

void ConfigMenu::renderChromeFooter(config::ClientConfig& cfg,
                                    Localization& loc,
                                    MenuLayout& layout,
                                    bool& dirty) {
    const auto& style = ImGui::GetStyle();
    ImGui::Separator();

    const char* hintTxt    = loc.tr(TextKey::FooterHint);
    const char* autoBtnTxt = loc.tr(TextKey::AutoSizeButton);
    const float autoBtnW   = ImGui::CalcTextSize(autoBtnTxt).x + style.FramePadding.x * 2.0f;

    const bool showAutoBtn = layout.visible(cfg.menuSizeManual);
    const float rowAvailW = layout.availWidth();
    ImGui::AlignTextToFramePadding();
    if (!layout.measuring() && !updateNoticeInHeader_ && platform::UpdateChecker::instance().updateAvailable()) {
        drawUpdateNotice(loc);
    } else {
        ImGui::TextDisabled("%s", hintTxt);
    }
    if (showAutoBtn) {
        if (layout.measuring() && layout.passWidth() <= 0.0f) {
            ImGui::SameLine(0.0f, style.ItemSpacing.x);
        } else {
            placeRightOnSameLine(rowAvailW, autoBtnW);
        }
        if (ImGui::Button(autoBtnTxt) && !layout.measuring()) {
            cfg.menuSizeManual = false;
            forceApplyAutoSize_ = true;
            // Back to the measured size; a real overflow is re-detected by the safety net.
            safetyBoostW_ = 0.0f;
            safetyBoostH_ = 0.0f;
            settledSameSizeFrames_ = 0;
            dirty = true;
            SVPLUS_LOG_INF_CAT("ui", "Clicked Auto size button -> resetting to automatic menu dimensions");
        }
        if (!layout.measuring() && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", loc.tr(TextKey::AutoSizeTooltip));
        }
    }
}

void ConfigMenu::render(config::ClientConfig& cfg,
                        Localization& loc,
                        const UiTextures& textures,
                        bool& outConfigDirty) {
    renderWithExtraTabs(cfg, loc, textures, {}, outConfigDirty);
}

void ConfigMenu::renderWithExtraTabs(config::ClientConfig& cfg,
                                     Localization& loc,
                                     const UiTextures& textures,
                                     std::span<const MenuTabSpec> extraTabs,
                                     bool& outConfigDirty,
                                     const std::function<void(MenuLayout&)>& extraGeneralRight) {
    if (!open_) {
        return;
    }

    if (closePopupOnNextFrame_) {
        closePopupOnNextFrame_ = false;
        if (GImGui != nullptr && GImGui->OpenPopupStack.Size > 0) {
            ImGui::ClosePopupToLevel(GImGui->OpenPopupStack.Size - 1, true);
        }
    }

    const auto& io = ImGui::GetIO();
    const float dispW = (std::max)(1.0f, io.DisplaySize.x);
    const float dispH = (std::max)(1.0f, io.DisplaySize.y);

    bool dirty = false;

    std::vector<MenuTabSpec> tabs;
    tabs.reserve(4u + extraTabs.size());
    tabs.push_back(MenuTabSpec{
        "TabGeneral",
        loc.tr(TextKey::TabGeneral),
        [&](MenuLayout& l) { renderGeneralTab(cfg, loc, textures, l, dirty, extraGeneralRight); }
    });
    tabs.push_back(MenuTabSpec{
        "TabAudio",
        loc.tr(TextKey::TabAudio),
        [&](MenuLayout& l) { renderAudioTab(cfg, loc, l, dirty); }
    });
    tabs.push_back(MenuTabSpec{
        "TabMicrophone",
        loc.tr(TextKey::TabMicrophone),
        [&](MenuLayout& l) { renderMicrophoneTab(cfg, loc, l, dirty); }
    });
    tabs.push_back(MenuTabSpec{
        "TabBlacklist",
        loc.tr(TextKey::TabBlacklist),
        [&](MenuLayout& l) { renderBlacklistTab(cfg, loc, textures, l, dirty); }
    });
    for (const auto& extra : extraTabs) {
        tabs.push_back(extra);
    }

    const auto now = std::chrono::steady_clock::now();
    const bool langChanged = (lastMeasuredLang_ != loc.activeLanguage());
    const bool extraChanged = (extraTabs.size() != lastExtraTabCount_);
    const bool hasExtraRight = static_cast<bool>(extraGeneralRight);
    const bool extraRightChanged = (hasExtraRight != lastHasExtraGeneralRight_);
    const bool condRemeasure = pendingCondRemeasure_;
    const bool intervalDue = !hasMeasured_ || (now - lastMeasureTime_) >= std::chrono::milliseconds(250);
    if (applyingOpeningLayout_ || langChanged || extraChanged || extraRightChanged || condRemeasure || intervalDue) {
        if (langChanged || extraChanged || extraRightChanged) {
            safetyBoostW_ = 0.0f;
            safetyBoostH_ = 0.0f;
        }
        measured_ = measureMenuWindowDimensions(
            tabs,
            [&](MenuLayout& l) { renderChromeHeader(cfg, loc, l); },
            [&](MenuLayout& l) { renderChromeFooter(cfg, loc, l, dirty); });
        hasMeasured_              = true;
        lastMeasuredLang_         = loc.activeLanguage();
        lastExtraTabCount_        = extraTabs.size();
        lastHasExtraGeneralRight_ = hasExtraRight;
        lastMeasureTime_          = now;
        pendingCondRemeasure_     = false;
    }

    const float reqMinW        = measured_.minSize.x + safetyBoostW_;
    const float reqMinNarrowH  = measured_.minSize.y + safetyBoostH_;
    const float baseMinWideH   = (measured_.minHeightAtWide > 0.0f) ? measured_.minHeightAtWide : measured_.minSize.y;
    const float reqMinWideH    = baseMinWideH + safetyBoostH_;
    const float reqPrefW       = (std::max)(reqMinW, measured_.preferredSize.x + safetyBoostW_);
    const float reqPrefH       = (std::max)(reqMinWideH, measured_.preferredSize.y + safetyBoostH_);

    const ImVec2 maxAllowed(dispW * 0.98f, dispH * 0.98f);
    const bool minExceedsScreen =
        (reqMinW > maxAllowed.x + 0.5f) ||
        (reqMinWideH > maxAllowed.y + 0.5f) ||
        (reqMinNarrowH > maxAllowed.y + 0.5f && reqPrefW > maxAllowed.x + 0.5f);

    MenuSizeConstraintData constraintData{};
    ImVec2 minConstraint{};
    ImVec2 maxConstraint{};
    if (minExceedsScreen) {
        constraintData.minW       = (std::min)(reqMinW, dispW);
        constraintData.wideW      = (std::min)(reqPrefW, dispW);
        constraintData.minNarrowH = (std::min)(reqMinNarrowH, dispH);
        constraintData.minWideH   = (std::min)(reqMinWideH, dispH);
        constraintData.maxW       = dispW;
        constraintData.maxH       = dispH;
        minConstraint = ImVec2(constraintData.minW, (std::min)(constraintData.minNarrowH, constraintData.minWideH));
        maxConstraint = ImVec2(dispW, dispH);
        if (!loggedSmallScreenInf_) {
            loggedSmallScreenInf_ = true;
            const float exceededH = (reqPrefW > maxAllowed.x + 0.5f) ? reqMinNarrowH : reqMinWideH;
            SVPLUS_LOG_INF_CAT(
                "ui",
                "Menu minimum size %.0fx%.0f exceeds screen %.0fx%.0f (lang=%s); using full screen with scrollbars",
                reqMinW, exceededH, dispW, dispH, Localization::codeOf(loc.activeLanguage()));
        }
    } else {
        constraintData.minW       = reqMinW;
        constraintData.wideW      = reqPrefW;
        constraintData.minNarrowH = (std::min)(reqMinNarrowH, maxAllowed.y);
        constraintData.minWideH   = (std::min)(reqMinWideH, maxAllowed.y);
        constraintData.maxW       = maxAllowed.x;
        constraintData.maxH       = maxAllowed.y;
        minConstraint = ImVec2(constraintData.minW, (std::min)(constraintData.minNarrowH, constraintData.minWideH));
        maxConstraint = maxAllowed;
    }

    char titleBuf[256]{};
    std::snprintf(titleBuf, sizeof(titleBuf), "%s###SvPlusConfig", loc.tr(TextKey::WindowTitle));
    // Last frame's window (position already updated by an ongoing drag), used to keep it on screen.
    ImGuiWindow* const existingWin = ImGui::FindWindowByName(titleBuf);
    const int heldSides = applyingOpeningLayout_ ? 0 : heldResizeSides(existingWin);
    constraintData.screenW     = dispW;
    constraintData.screenH     = dispH;
    constraintData.resizeSides = heldSides;
    ImGui::SetNextWindowSizeConstraints(minConstraint, maxConstraint, &menuSizeConstraintCallback, &constraintData);

    float desiredW = minExceedsScreen
        ? dispW
        : ((cfg.menuSizeManual && cfg.menuW > 0.0f) ? std::round(cfg.menuW * dispW) : reqPrefW);
    desiredW = std::clamp(desiredW, constraintData.minW, constraintData.maxW);
    const float minHForDesiredW =
        (desiredW + 0.5f >= constraintData.wideW) ? constraintData.minWideH : constraintData.minNarrowH;

    float desiredH = minExceedsScreen
        ? dispH
        : ((cfg.menuSizeManual && cfg.menuH > 0.0f) ? std::round(cfg.menuH * dispH) : reqPrefH);
    desiredH = std::clamp(desiredH, minHForDesiredW, constraintData.maxH);

    const bool autoNeedsApply =
        !cfg.menuSizeManual &&
        (std::fabs(desiredW - lastAppliedCodeSize_.x) > 2.0f ||
         std::fabs(desiredH - lastAppliedCodeSize_.y) > 2.0f);
    const bool manualNeedsClampApply =
        cfg.menuSizeManual && cfg.menuW > 0.0f && cfg.menuH > 0.0f &&
        (std::fabs(desiredW - cfg.menuW * dispW) > 1.5f ||
         std::fabs(desiredH - cfg.menuH * dispH) > 1.5f);

    const bool programmaticSize =
        applyingOpeningLayout_ || forceApplyAutoSize_ || safetyNetForceSize_ ||
        autoNeedsApply || manualNeedsClampApply;

    if (programmaticSize) {
        ImGui::SetNextWindowSize(ImVec2(desiredW, desiredH), ImGuiCond_Always);
    } else if (!hasMeasured_) {
        ImGui::SetNextWindowSize(ImVec2(desiredW, desiredH), ImGuiCond_FirstUseEver);
    }

    if (applyingOpeningLayout_) {
        const float targetX = (cfg.menuX >= 0.0f)
            ? std::clamp(cfg.menuX * dispW, 0.0f, (std::max)(0.0f, dispW - desiredW))
            : (std::max)(0.0f, (dispW - desiredW) * 0.5f);
        const float targetY = (cfg.menuY >= 0.0f)
            ? std::clamp(cfg.menuY * dispH, 0.0f, (std::max)(0.0f, dispH - desiredH))
            : (std::max)(0.0f, (dispH - desiredH) * 0.5f);
        ImGui::SetNextWindowPos(ImVec2(targetX, targetY), ImGuiCond_Always);
        expectedWindowPos_ = ImVec2(targetX, targetY);
    } else if (heldSides == 0) {
        // Keep the window wholly on screen BEFORE Begin, so ImGui lays out the frame (clip rect,
        // content region) at the final position. Moving it after Begin left the content region
        // one frame behind, and the overflow safety net read that gap as missing width/height.
        // Skipped while an edge is being dragged: the size callback stops that edge instead.
        const ImVec2 curPos   = existingWin ? existingWin->Pos : expectedWindowPos_;
        const ImVec2 nextSize = (programmaticSize || !existingWin) ? ImVec2(desiredW, desiredH) : existingWin->SizeFull;
        const float clampedX = std::clamp(curPos.x, 0.0f, (std::max)(0.0f, dispW - nextSize.x));
        const float clampedY = std::clamp(curPos.y, 0.0f, (std::max)(0.0f, dispH - nextSize.y));
        if (std::fabs(clampedX - curPos.x) > 0.5f || std::fabs(clampedY - curPos.y) > 0.5f) {
            ImGui::SetNextWindowPos(ImVec2(clampedX, clampedY), ImGuiCond_Always);
            const bool userMovedIt =
                std::fabs(curPos.x - expectedWindowPos_.x) > 1.5f ||
                std::fabs(curPos.y - expectedWindowPos_.y) > 1.5f;
            if (!userMovedIt) {
                // Pushed by our own size change: keep a centred default centred.
                expectedWindowPos_ = ImVec2(clampedX, clampedY);
                if (cfg.menuX >= 0.0f || cfg.menuY >= 0.0f) {
                    cfg.menuX = std::clamp(clampedX / dispW, 0.0f, 1.0f);
                    cfg.menuY = std::clamp(clampedY / dispH, 0.0f, 1.0f);
                    dirty = true;
                }
            }
            // A user drag is saved after Begin, where the position differs from expectedWindowPos_.
        }
    }

    const bool wasOpening = applyingOpeningLayout_;
    applyingOpeningLayout_ = false;
    forceApplyAutoSize_    = false;
    safetyNetForceSize_    = false;

    bool keepOpen = open_;

    const ImGuiWindowFlags winFlags =
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoSavedSettings |
        (minExceedsScreen
             ? ImGuiWindowFlags_HorizontalScrollbar
             : (ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse));

    if (ImGui::Begin(titleBuf, &keepOpen, winFlags)) {
        const ImVec2 winPos  = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();

        if (wasOpening) {
            lastAppliedCodeSize_ = winSize;
            expectedWindowPos_   = winPos;
        } else {
            if (std::fabs(winPos.x - expectedWindowPos_.x) > 1.5f ||
                std::fabs(winPos.y - expectedWindowPos_.y) > 1.5f) {
                cfg.menuX = std::clamp(winPos.x / dispW, 0.0f, 1.0f);
                cfg.menuY = std::clamp(winPos.y / dispH, 0.0f, 1.0f);
                expectedWindowPos_ = winPos;
                dirty = true;
            }

            if (programmaticSize) {
                lastAppliedCodeSize_ = winSize;
                if (cfg.menuSizeManual &&
                    (std::fabs(winSize.x - cfg.menuW * dispW) > 1.5f ||
                     std::fabs(winSize.y - cfg.menuH * dispH) > 1.5f)) {
                    cfg.menuW = std::clamp(winSize.x / dispW, 0.05f, 1.0f);
                    cfg.menuH = std::clamp(winSize.y / dispH, 0.05f, 1.0f);
                    dirty = true;
                }
            } else if (std::fabs(winSize.x - lastAppliedCodeSize_.x) > 1.5f ||
                       std::fabs(winSize.y - lastAppliedCodeSize_.y) > 1.5f) {
                cfg.menuSizeManual = true;
                cfg.menuW = std::clamp(winSize.x / dispW, 0.05f, 1.0f);
                cfg.menuH = std::clamp(winSize.y / dispH, 0.05f, 1.0f);
                lastAppliedCodeSize_ = winSize;
                dirty = true;
            }
            // Staying on screen is handled before Begin (next frame for a size change made by
            // this frame), never with SetWindowPos here: see the comment above Begin.
        }

        MenuLayout normalLayout(MeasureMode::Normal);
        const float innerAvailW = normalLayout.availWidth();
        const float innerAvailH = normalLayout.availHeight();
        const char* activeTabLogName = "General";
        bool switchedTabThisFrame = false;
        std::uint64_t hdrCondSig = 0ULL;
        std::uint64_t tabCondSig = 0ULL;
        std::uint64_t ftrCondSig = 0ULL;
        std::size_t drawnTabIdx  = 0u;

        ImGui::BeginGroup();
        normalLayout.resetCondTrack();
        renderChromeHeader(cfg, loc, normalLayout);
        hdrCondSig = normalLayout.condSignature();

        if (ImGui::BeginTabBar("##SvPlusTabs")) {
            auto switchTab = [&](int idx, const char* tabLabel) {
                if (activeTab_ != idx) {
                    switchedTabThisFrame = true;
                    if (activeTab_ == 2) {
                        auto& capture = audio::CaptureEngine::instance();
                        if (capture.isMicMonitorEnabled()) {
                            capture.setMicMonitorEnabled(false, "tab_changed");
                        }
                    }
                    activeTab_ = idx;
                    SVPLUS_LOG_INF_CAT("ui", "Switched config tab -> %s", tabLabel);
                }
            };
            for (std::size_t idx = 0; idx < tabs.size(); ++idx) {
                char tabBuf[128]{};
                const char* idPart = tabs[idx].id ? tabs[idx].id : "Tab";
                const char* lblPart = tabs[idx].label ? tabs[idx].label : "Tab";
                std::snprintf(tabBuf, sizeof(tabBuf), "%s###%s", lblPart, idPart);
                if (ImGui::BeginTabItem(tabBuf)) {
                    const char* logLabel =
                        (idx == 0) ? "General" :
                        (idx == 1) ? "Audio" :
                        (idx == 2) ? "Microphone" :
                        (idx == 3) ? "Players" : idPart;
                    switchTab(static_cast<int>(idx), logLabel);
                    activeTabLogName = logLabel;
                    drawnTabIdx = idx;
                    normalLayout.resetCondTrack();
                    if (tabs[idx].draw) {
                        tabs[idx].draw(normalLayout);
                    }
                    tabCondSig = normalLayout.condSignature();
                    ImGui::EndTabItem();
                }
            }
            ImGui::EndTabBar();
        }

        normalLayout.resetCondTrack();
        renderChromeFooter(cfg, loc, normalLayout, dirty);
        ftrCondSig = normalLayout.condSignature();
        ImGui::EndGroup();

        const std::uint64_t frameChromeCondSig =
            hdrCondSig ^ (ftrCondSig + 0x9e3779b97f4a7c15ULL + (hdrCondSig << 6) + (hdrCondSig >> 2));
        const bool condChangedThisFrame =
            (frameChromeCondSig != measured_.chromeCondSig) ||
            (drawnTabIdx < measured_.tabCondSigs.size() && tabCondSig != measured_.tabCondSigs[drawnTabIdx]);
        if (condChangedThisFrame) {
            pendingCondRemeasure_ = true;
        }

        const ImVec2 groupSz = ImGui::GetItemRectSize();
        const bool activelyResizing = isActivelyResizingWindow(ImGui::GetCurrentWindowRead());
        const bool sizeChangedFromPrev =
            std::fabs(winSize.x - prevObservedWinSize_.x) > 0.5f ||
            std::fabs(winSize.y - prevObservedWinSize_.y) > 0.5f;
        prevObservedWinSize_ = winSize;
        // The overflow safety net only judges a window that is standing still: a moving
        // window is never the reason content does not fit.
        const bool posChangedFromPrev =
            std::fabs(winPos.x - prevObservedWinPos_.x) > 0.5f ||
            std::fabs(winPos.y - prevObservedWinPos_.y) > 0.5f;
        prevObservedWinPos_ = winPos;

        const bool langSwitchedMidFrame = (loc.activeLanguage() != lastMeasuredLang_);
        if (wasOpening || programmaticSize || langChanged || langSwitchedMidFrame ||
            extraChanged || extraRightChanged ||
            condRemeasure || switchedTabThisFrame || condChangedThisFrame ||
            activelyResizing || sizeChangedFromPrev || posChangedFromPrev) {
            settledSameSizeFrames_ = 0;
        } else {
            ++settledSameSizeFrames_;
        }

        const float overX = (std::max)(0.0f, groupSz.x - innerAvailW);
        const float overY = (std::max)(0.0f, groupSz.y - innerAvailH);
        if (!minExceedsScreen && !langSwitchedMidFrame && settledSameSizeFrames_ >= 2 && (overX > 0.5f || overY > 0.5f)) {
            const float addW = (overX > 0.5f) ? std::ceil(overX) : 0.0f;
            const float addH = (overY > 0.5f) ? std::ceil(overY) : 0.0f;
            const float nextW = (std::min)(maxConstraint.x, winSize.x + addW);
            const float nextH = (std::min)(maxConstraint.y, winSize.y + addH);
            if (nextW > winSize.x + 0.5f || nextH > winSize.y + 0.5f) {
                safetyBoostW_ += (std::max)(0.0f, nextW - winSize.x);
                safetyBoostH_ += (std::max)(0.0f, nextH - winSize.y);
                safetyNetForceSize_ = true;
                settledSameSizeFrames_ = 0;
                if (cfg.menuSizeManual) {
                    cfg.menuW = std::clamp(nextW / dispW, 0.05f, 1.0f);
                    cfg.menuH = std::clamp(nextH / dispH, 0.05f, 1.0f);
                    dirty = true;
                }
                const std::size_t langIdx = static_cast<std::size_t>(loc.activeLanguage());
                const std::size_t tabIdx  = static_cast<std::size_t>((std::clamp)(activeTab_, 0, 15));
                if (langIdx < Localization::kLanguageCount && !loggedOverflowWarn_[langIdx][tabIdx]) {
                    loggedOverflowWarn_[langIdx][tabIdx] = true;
                    SVPLUS_LOG_WRN_CAT(
                        "ui",
                        "layout overflow on tab %s: +%.0fx%.0f px; the measurement missed a case",
                        activeTabLogName,
                        addW,
                        addH);
                }
            }
        }
    }
    ImGui::End();

    anyPopupOpenLastFrame_ = (GImGui != nullptr && GImGui->OpenPopupStack.Size > 0);
    textInputActiveLastFrame_ = ImGui::GetIO().WantTextInput;
    if (!keepOpen) {
        setOpen(false);
    }

    if (dirty) {
        outConfigDirty = true;
    }
}

void ConfigMenu::renderGeneralTabWithLayout(config::ClientConfig& cfg,
                                            Localization& loc,
                                            const UiTextures& textures,
                                            MenuLayout& layout,
                                            bool& dirty) {
    renderGeneralTab(cfg, loc, textures, layout, dirty);
}

void ConfigMenu::renderAudioTabWithLayout(config::ClientConfig& cfg,
                                          Localization& loc,
                                          MenuLayout& layout,
                                          bool& dirty) {
    renderAudioTab(cfg, loc, layout, dirty);
}

void ConfigMenu::renderGeneralTab(config::ClientConfig& cfg,
                                  Localization& loc,
                                  const UiTextures& textures,
                                  MenuLayout& layout,
                                  bool& dirty,
                                  const std::function<void(MenuLayout&)>& extraRight) {
    const auto& style = ImGui::GetStyle();
    const float uiAlpha = style.Alpha;
    const auto& voiceClient = net::VoiceClient::instance();
    const bool occlusionOn =
        voiceClient.isVoiceConnected() && voiceClient.isServerPlus() && voiceClient.isVoiceOcclusionEnabled();
    if (layout.visible(occlusionOn)) {
        ImGui::TextDisabled("%s", loc.tr(TextKey::VoiceOcclusionServerOn));
        ImGui::Spacing();
    }

    const float startLocalX = ImGui::GetCursorPosX();
    const float startLocalY = ImGui::GetCursorPosY();
    const float topScreenY  = ImGui::GetCursorScreenPos().y;
    const float winLeftScreenX = ImGui::GetCursorScreenPos().x - startLocalX;
    const float colGap      = style.ItemSpacing.x * 2.0f + 4.0f;
    const float resetBtnReserve =
        style.ItemSpacing.x + ImGui::CalcTextSize(loc.tr(TextKey::ResetButton)).x + style.FramePadding.x * 2.0f;
    const float knownRightMinBudget = (layout.measuring() && layout.passWidth() <= 0.0f)
        ? 0.0f
        : ((generalRightMinW_ > 0.0f ? generalRightMinW_ : lastGeneralRightW_) + colGap);
    float sepY1 = 0.0f;
    float sepY2 = 0.0f;

    // -------------------------------------------------------------------------
    // Left Column: Language, Hotkey, Micro HUD, Overhead 3D Icons
    // -------------------------------------------------------------------------
    ImGui::BeginGroup();
    {
        const auto langs = Localization::languages();
        const char* currentNative = Localization::nativeNameOf(loc.activeLanguage());
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s:", loc.tr(TextKey::LanguageLabel));
        const float langLabelReserve =
            ImGui::CalcTextSize(loc.tr(TextKey::LanguageLabel)).x + 12.0f + style.ItemSpacing.x;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(layout.flexWidth(160.0f, 205.0f, knownRightMinBudget + langLabelReserve));
        if (ImGui::BeginCombo("##LangCombo", currentNative) && !layout.measuring()) {
            for (const auto& info : langs) {
                const bool selected = (info.id == loc.activeLanguage());
                if (ImGui::Selectable(info.nativeName, selected)) {
                    loc.setActiveLanguage(info.id);
                    cfg.language = info.code;
                    dirty = true;
                    SVPLUS_LOG_INF_CAT("ui", "Selected language '%s' (%s)", info.code, info.nativeName);
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }

        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s:", loc.tr(TextKey::HotkeyLabel));
        ImGui::SameLine();
        const std::string keyLabel = capturingHotkey_
            ? std::string(loc.tr(TextKey::HotkeyPressAny))
            : config::formatVirtualKeyName(cfg.menuHotkey);
        const char* longestKeyLbl = layout.longestText(
            keyLabel.c_str(),
            {loc.tr(TextKey::HotkeyPressAny), "Mouse Mid", "CapsLock", "PageDown", "Backspace"});
        const float hotkeyBtnW = (std::max)(140.0f, ImGui::CalcTextSize(longestKeyLbl).x + style.FramePadding.x * 2.0f);
        if (ImGui::Button((keyLabel + "##MenuHotkeyBtn").c_str(), ImVec2(hotkeyBtnW, 0.0f)) && !layout.measuring()) {
            capturingHotkey_ = true;
            capturingDeafenHotkey_ = false;
            deafenHotkeyMenuConflict_ = false;
        }
        ImGui::SameLine();
        if (ImGui::Button(loc.tr(TextKey::HotkeyResetDefault)) && !layout.measuring()) {
            capturingHotkey_ = false;
            if (cfg.menuHotkey != config::kDefaultMenuHotkey) {
                cfg.menuHotkey = config::kDefaultMenuHotkey;
                if (cfg.deafenHotkey == cfg.menuHotkey) {
                    cfg.deafenHotkey = 0;
                }
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset Hotkey -> default 0x%02X",
                               static_cast<unsigned>(config::kDefaultMenuHotkey));
        }

        sepY1 = layout.columnSeparator();

        constexpr float kMicroPreviewMaxPx = 42.0f * config::kMaxMicroIconScale;
        const float microSliderReserve = knownRightMinBudget + resetBtnReserve + 12.0f + kMicroPreviewMaxPx;
        ImGui::BeginGroup();
        if (ImGui::Checkbox(loc.tr(TextKey::ShowMicroIcon), &cfg.showMicroIcon) && !layout.measuring()) {
            dirty = true;
        }
        ImGui::BeginDisabled(!cfg.showMicroIcon);
        ImGui::TextUnformatted(loc.tr(TextKey::MicroIconScale));
        const float microScaleRowCenterY = ImGui::GetCursorScreenPos().y + ImGui::GetFrameHeight() * 0.5f;
        if (sliderFloatWithArrows("##MicroIconScaleSlider", cfg.microIconScale,
                                  config::kMinMicroIconScale, config::kMaxMicroIconScale,
                                  0.01f, "%.2fx",
                                  layout.flexWidth(150.0f, 175.0f, microSliderReserve)) && !layout.measuring()) {
            dirty = true;
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(loc.tr(TextKey::ResetButton)) + "##ResetMicroScale").c_str()) && !layout.measuring()) {
            if (cfg.microIconScale != config::kDefaultMicroIconScale) {
                cfg.microIconScale = config::kDefaultMicroIconScale;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset MicroIconScale -> %.2f", cfg.microIconScale);
        }
        ImGui::EndDisabled();

        if (ImGui::Button(loc.tr(TextKey::ResetMicroPosition)) && !layout.measuring()) {
            cfg.microIconX = config::kDefaultMicroIconX;
            cfg.microIconY = config::kDefaultMicroIconY;
            HudOverlay::instance().requestResetMicroPosition();
            dirty = true;
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset MicroIconPosition");
        }
        ImGui::EndGroup();
        {
            const ImVec2 ctrlMin = ImGui::GetItemRectMin();
            const ImVec2 ctrlMax = ImGui::GetItemRectMax();
            const float previewX = ctrlMax.x + 12.0f;
            ImGui::BeginDisabled(!cfg.showMicroIcon);
            beginRowAlignedPreview(previewX, microScaleRowCenterY, kMicroPreviewMaxPx, ctrlMin.y);
            drawRealSizeIconPreview(
                reinterpret_cast<ImTextureID>(textures.microActive),
                42.0f * std::clamp(cfg.microIconScale, config::kMinMicroIconScale, config::kMaxMicroIconScale),
                kMicroPreviewMaxPx,
                uiAlpha,
                !layout.measuring());
            ImGui::EndDisabled();
            endRowAlignedPreviews(ctrlMin.x, (std::max)(ctrlMax.y, ImGui::GetItemRectMax().y));
        }

        sepY2 = layout.columnSeparator();

        constexpr float kOverheadPreviewMaxPx = 28.0f * config::kMaxSpeakerIconScale;
        const float overheadSliderReserve = knownRightMinBudget + resetBtnReserve + 12.0f + kOverheadPreviewMaxPx;
        ImGui::BeginGroup();
        if (ImGui::Checkbox(loc.tr(TextKey::ShowOverheadIcons), &cfg.showOverheadIcons) && !layout.measuring()) {
            dirty = true;
        }
        ImGui::BeginDisabled(!cfg.showOverheadIcons);

        ImGui::TextUnformatted(loc.tr(TextKey::OverheadIconBgOpacity));
        const float overheadOpacityRowCenterY = ImGui::GetCursorScreenPos().y + ImGui::GetFrameHeight() * 0.5f;
        int opacityVal = std::clamp(cfg.overheadIconBgOpacity, 0, 100);
        if (sliderIntWithArrows("##OverheadOpacitySlider", opacityVal, 0, 100, 1, "%d%%",
                                layout.flexWidth(150.0f, 175.0f, overheadSliderReserve)) && !layout.measuring()) {
            if (opacityVal != cfg.overheadIconBgOpacity) {
                cfg.overheadIconBgOpacity = opacityVal;
                dirty = true;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(loc.tr(TextKey::ResetButton)) + "##ResetOverheadOpacity").c_str()) && !layout.measuring()) {
            if (cfg.overheadIconBgOpacity != config::kDefaultOverheadIconBgOpacity) {
                cfg.overheadIconBgOpacity = config::kDefaultOverheadIconBgOpacity;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset OverheadIconBgOpacity -> %d%%", cfg.overheadIconBgOpacity);
        }

        ImGui::TextUnformatted(loc.tr(TextKey::SpeakerIconScale));
        const float overheadScaleRowCenterY = ImGui::GetCursorScreenPos().y + ImGui::GetFrameHeight() * 0.5f;
        if (sliderFloatWithArrows("##SpeakerIconScaleSlider", cfg.speakerIconScale,
                                  config::kMinSpeakerIconScale, config::kMaxSpeakerIconScale,
                                  0.01f, "%.2fx",
                                  layout.flexWidth(150.0f, 175.0f, overheadSliderReserve)) && !layout.measuring()) {
            dirty = true;
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(loc.tr(TextKey::ResetButton)) + "##ResetSpeakerIconScale").c_str()) && !layout.measuring()) {
            if (cfg.speakerIconScale != config::kDefaultSpeakerIconScale) {
                cfg.speakerIconScale = config::kDefaultSpeakerIconScale;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset SpeakerIconScale -> %.2f", cfg.speakerIconScale);
        }

        ImGui::TextUnformatted(loc.tr(TextKey::OverheadIconHeight));
        int heightVal = std::clamp(cfg.overheadIconHeight, 0, 60);
        if (sliderIntWithArrows("##OverheadHeightSlider", heightVal, 0, 60, 1, "%d px",
                                layout.flexWidth(150.0f, 175.0f, overheadSliderReserve)) && !layout.measuring()) {
            if (heightVal != cfg.overheadIconHeight) {
                cfg.overheadIconHeight = heightVal;
                dirty = true;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(loc.tr(TextKey::ResetButton)) + "##ResetOverheadHeight").c_str()) && !layout.measuring()) {
            if (cfg.overheadIconHeight != config::kDefaultOverheadIconHeight) {
                cfg.overheadIconHeight = config::kDefaultOverheadIconHeight;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset OverheadIconHeight -> %d px", cfg.overheadIconHeight);
        }

        ImGui::EndDisabled();
        ImGui::EndGroup();
        {
            // Both previews share one centre column; each lines up with the slider it previews.
            const ImVec2 ctrlMin = ImGui::GetItemRectMin();
            const ImVec2 ctrlMax = ImGui::GetItemRectMax();
            const float columnX = ctrlMax.x + 12.0f;
            const float columnW = (std::max)(kOverheadPreviewMaxPx, kOverheadOpacityPreviewPx);
            ImGui::BeginDisabled(!cfg.showOverheadIcons);
            beginRowAlignedPreview(columnX + (columnW - kOverheadOpacityPreviewPx) * 0.5f,
                                   overheadOpacityRowCenterY, kOverheadOpacityPreviewPx, ctrlMin.y);
            drawOverheadPreviewBox(
                reinterpret_cast<ImTextureID>(textures.speaker),
                cfg.overheadIconBgOpacity,
                uiAlpha,
                !layout.measuring());
            const float opacityPreviewBottom = ImGui::GetItemRectMax().y;
            beginRowAlignedPreview(columnX + (columnW - kOverheadPreviewMaxPx) * 0.5f,
                                   overheadScaleRowCenterY, kOverheadPreviewMaxPx,
                                   opacityPreviewBottom + ImGui::GetStyle().ItemSpacing.y);
            drawRealSizeIconPreview(
                reinterpret_cast<ImTextureID>(textures.speaker),
                28.0f * std::clamp(cfg.speakerIconScale, config::kMinSpeakerIconScale, config::kMaxSpeakerIconScale),
                kOverheadPreviewMaxPx,
                uiAlpha,
                !layout.measuring());
            ImGui::EndDisabled();
            endRowAlignedPreviews(ctrlMin.x, (std::max)(ctrlMax.y, ImGui::GetItemRectMax().y));
        }
    }
    ImGui::EndGroup();
    const ImVec2 leftSize = ImGui::GetItemRectSize();

    constexpr float kMaxPreviewScale = config::kMaxSpeakerListScale;
    ImFont* listFnt = ImGui::GetFont();
    const float baseListFontPx = listFnt ? listFnt->FontSize : 17.0f;
    const char* sampleListName = "Player [0]";
    const float maxIconSz = 16.0f * kMaxPreviewScale;
    const float maxFontPx = baseListFontPx * kMaxPreviewScale;
    const ImVec2 maxTxtSz = listFnt
        ? listFnt->CalcTextSizeA(maxFontPx, FLT_MAX, 0.0f, sampleListName)
        : ImVec2(72.0f * kMaxPreviewScale, baseListFontPx * kMaxPreviewScale);
    const float maxBoxW = maxIconSz + 6.0f + maxTxtSz.x + 12.0f;
    const float maxBoxH = (std::max)(maxIconSz, maxTxtSz.y) + 8.0f;

    const bool unboundedWidth = (layout.measuring() && layout.passWidth() <= 0.0f);
    const float minRightStart = leftSize.x + colGap;
    const float measuredRightW = [&]() noexcept {
        if (layout.measuring()) {
            return (layout.mode() == MeasureMode::MeasurePreferred)
                ? generalRightPrefW_
                : generalRightMinW_;
        }
        if (generalRightPrefW_ > 0.0f && minRightStart + generalRightPrefW_ <= layout.availWidth() + 0.5f) {
            return generalRightPrefW_;
        }
        if (generalRightMinW_ > 0.0f) {
            return generalRightMinW_;
        }
        return lastGeneralRightW_;
    }();
    const float slack = (std::max)(0.0f, layout.availWidth() - (minRightStart + measuredRightW));
    const float idealMid = (layout.availWidth() + colGap) * 0.5f;
    const float rightStartOffset = unboundedWidth
        ? minRightStart
        : std::clamp(idealMid, minRightStart, minRightStart + slack);

    // -------------------------------------------------------------------------
    // Right Column: Speaker List HUD Controls & Fixed-Max Preview Box
    // -------------------------------------------------------------------------
    float sepRightY = 0.0f;
    ImGui::SetCursorPos(ImVec2(startLocalX + rightStartOffset, startLocalY));
    ImGui::BeginGroup();
    {
        if (ImGui::Checkbox(loc.tr(TextKey::ShowSpeakerList), &cfg.showSpeakerList) && !layout.measuring()) {
            dirty = true;
        }
        ImGui::BeginDisabled(!cfg.showSpeakerList);

        if (ImGui::Checkbox(loc.tr(TextKey::ShowSpeakerListHeader), &cfg.speakerListHeader) && !layout.measuring()) {
            dirty = true;
        }
        if (ImGui::Checkbox(loc.tr(TextKey::ShowSpeakerListBg), &cfg.speakerListBg) && !layout.measuring()) {
            dirty = true;
        }

        ImGui::BeginDisabled(!cfg.speakerListBg);
        ImGui::TextUnformatted(loc.tr(TextKey::SpeakerListBgOpacity));
        int bgOpacityVal = std::clamp(cfg.speakerListBgOpacity, 0, 100);
        if (sliderIntWithArrows("##ListBgOpacitySlider", bgOpacityVal, 0, 100, 1, "%d%%",
                                layout.flexWidth(160.0f, 205.0f, resetBtnReserve)) && !layout.measuring()) {
            if (bgOpacityVal != cfg.speakerListBgOpacity) {
                cfg.speakerListBgOpacity = bgOpacityVal;
                dirty = true;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(loc.tr(TextKey::ResetButton)) + "##ResetListBgOpacity").c_str()) && !layout.measuring()) {
            if (cfg.speakerListBgOpacity != config::kDefaultSpeakerListBgOpacity) {
                cfg.speakerListBgOpacity = config::kDefaultSpeakerListBgOpacity;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset SpeakerListBgOpacity -> %d%%", cfg.speakerListBgOpacity);
        }
        ImGui::EndDisabled();

        ImGui::Spacing();
        ImGui::BeginGroup();
        ImGui::TextUnformatted(loc.tr(TextKey::SpeakerListScale));
        const float listScaleRowCenterY = ImGui::GetCursorScreenPos().y + ImGui::GetFrameHeight() * 0.5f;
        if (sliderFloatWithArrows("##ListScaleSlider", cfg.speakerListScale,
                                  config::kMinSpeakerListScale, config::kMaxSpeakerListScale,
                                  0.01f, "%.2fx",
                                  layout.flexWidth(160.0f, 205.0f, resetBtnReserve + 12.0f + maxBoxW)) && !layout.measuring()) {
            dirty = true;
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(loc.tr(TextKey::ResetButton)) + "##ResetListScale").c_str()) && !layout.measuring()) {
            if (cfg.speakerListScale != config::kDefaultSpeakerListScale) {
                cfg.speakerListScale = config::kDefaultSpeakerListScale;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset SpeakerListScale -> %.2f", cfg.speakerListScale);
        }
        ImGui::EndGroup();

        // Fixed max-scale reservation box so dragging SpeakerListScale never shifts layout;
        // its centre lines up with the scale slider row.
        {
            const ImVec2 ctrlMin = ImGui::GetItemRectMin();
            const ImVec2 ctrlMax = ImGui::GetItemRectMax();
            beginRowAlignedPreview(ctrlMax.x + 12.0f, listScaleRowCenterY, maxBoxH, ctrlMin.y);
            ImGui::Dummy(ImVec2(maxBoxW, maxBoxH));

            if (!layout.measuring()) {
                const ImVec2 bMin = ImGui::GetItemRectMin();
                const ImVec2 bMax = ImGui::GetItemRectMax();
                const ImVec2 boxCenter((bMin.x + bMax.x) * 0.5f, (bMin.y + bMax.y) * 0.5f);

                const float sc     = std::clamp(cfg.speakerListScale, config::kMinSpeakerListScale, config::kMaxSpeakerListScale);
                const float iconSz = 16.0f * sc;
                const float fontSz = baseListFontPx * sc;
                const ImVec2 txtSz = listFnt
                    ? listFnt->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, sampleListName)
                    : ImVec2(72.0f * sc, 17.0f * sc);
                const float rowW = iconSz + 6.0f + txtSz.x + 12.0f;
                const float rowH = (std::max)(iconSz, txtSz.y) + 8.0f;

                // Left-aligned like the real list, so it grows away from the Reset button.
                const ImVec2 pMin(bMin.x, boxCenter.y - rowH * 0.5f);
                const ImVec2 pMax(bMin.x + rowW, boxCenter.y + rowH * 0.5f);

                ImDrawList* dl = ImGui::GetWindowDrawList();
                const int bgA = cfg.speakerListBg
                    ? static_cast<int>(std::lround((255.0f * cfg.speakerListBgOpacity / 100.0f) * uiAlpha))
                    : 0;
                if (bgA > 0) {
                    dl->AddRectFilled(pMin, pMax, IM_COL32(18, 22, 29, bgA), 4.0f);
                }
                const float iy = (pMin.y + pMax.y - iconSz) * 0.5f;
                if (textures.speaker) {
                    dl->AddImage(
                        reinterpret_cast<ImTextureID>(textures.speaker),
                        ImVec2(pMin.x + 5.0f, iy),
                        ImVec2(pMin.x + 5.0f + iconSz, iy + iconSz),
                        ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                        IM_COL32(255, 255, 255, static_cast<int>(255 * uiAlpha)));
                }
                const float ty = (pMin.y + pMax.y - txtSz.y) * 0.5f;
                const float tx = pMin.x + 5.0f + iconSz + 5.0f;
                const float o = (std::max)(1.0f, 1.0f * sc);
                const int fgA = static_cast<int>(255 * uiAlpha);
                const ImU32 outCol = IM_COL32(0, 0, 0, fgA);
                constexpr float kDirs[8][2] = {
                    {-1.0f, -1.0f}, {0.0f, -1.0f}, {1.0f, -1.0f},
                    {-1.0f,  0.0f},                {1.0f,  0.0f},
                    {-1.0f,  1.0f}, {0.0f,  1.0f}, {1.0f,  1.0f},
                };
                for (const auto& d : kDirs) {
                    dl->AddText(listFnt, fontSz, ImVec2(tx + d[0] * o, ty + d[1] * o), outCol, sampleListName);
                }
                dl->AddText(listFnt, fontSz, ImVec2(tx, ty), IM_COL32(255, 255, 255, fgA), sampleListName);
            }
            // At the largest scales the preview overhangs the slider row by a few pixels; that fits
            // inside the Spacing() + ItemSpacing below, so the rows keep their usual rhythm.
            endRowAlignedPreviews(ctrlMin.x, ctrlMax.y);
        }

        ImGui::Spacing();
        ImGui::TextUnformatted(loc.tr(TextKey::SpeakerListMax));
        if (!layout.measuring() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("%s", loc.tr(TextKey::SpeakerListMaxTooltip));
        }
        int maxVal = std::clamp(cfg.speakerListMax, 1, 15);
        SliderArrowResult maxListRes{};
        if (sliderIntWithArrows("##ListMaxSlider", maxVal, 1, 15, 1, "%d",
                                layout.flexWidth(160.0f, 205.0f, resetBtnReserve),
                                nullptr, &maxListRes) && !layout.measuring()) {
            cfg.speakerListMax = std::clamp(maxVal, 1, 15);
            dirty = true;
        }
        if (!layout.measuring() && maxListRes.anyHovered) {
            ImGui::SetTooltip("%s", loc.tr(TextKey::SpeakerListMaxTooltip));
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(loc.tr(TextKey::ResetButton)) + "##ResetListMax").c_str()) && !layout.measuring()) {
            if (cfg.speakerListMax != config::kDefaultSpeakerListMax) {
                cfg.speakerListMax = config::kDefaultSpeakerListMax;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset SpeakerListMax -> %d", cfg.speakerListMax);
        }

        ImGui::Spacing();
        if (ImGui::Button(loc.tr(TextKey::ResetSpeakerListPosition)) && !layout.measuring()) {
            cfg.speakerListX = config::kDefaultSpeakerListX;
            cfg.speakerListY = config::kDefaultSpeakerListY;
            HudOverlay::instance().requestResetSpeakerListPosition();
            dirty = true;
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset SpeakerListPosition");
        }

        ImGui::EndDisabled();

        sepRightY = layout.columnSeparator();
        if (ImGui::Checkbox(loc.tr(TextKey::ShowChannelBox), &cfg.showChannelBox) && !layout.measuring()) {
            dirty = true;
        }
        if (!layout.measuring() && ImGui::IsItemHovered()) {
            setWrappedTooltip(loc.tr(TextKey::ShowChannelBoxTip));
        }
        ImGui::BeginDisabled(!cfg.showChannelBox);
        // Labels beside the sliders (not above) keep this section short enough for 768-pixel screens.
        const char* chOpLbl = loc.tr(TextKey::ChannelBoxBgOpacity);
        const char* chScLbl = loc.tr(TextKey::ChannelBoxScale);
        const float chLblW = (std::max)(ImGui::CalcTextSize(chOpLbl).x, ImGui::CalcTextSize(chScLbl).x) +
                             style.ItemSpacing.x * 2.0f;
        const float chSliderW = layout.flexWidth(110.0f, 160.0f, chLblW + resetBtnReserve);
        int chOpacity = std::clamp(cfg.channelBoxBgOpacity, 0, 100);
        if (sliderIntWithArrows("##ChannelBoxOpacitySlider", chOpacity, 0, 100, 1, "%d%%",
                                chSliderW, chOpLbl) && !layout.measuring()) {
            if (chOpacity != cfg.channelBoxBgOpacity) {
                cfg.channelBoxBgOpacity = chOpacity;
                dirty = true;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(loc.tr(TextKey::ResetButton)) + "##ResetChannelBoxOpacity").c_str()) && !layout.measuring()) {
            if (cfg.channelBoxBgOpacity != config::kDefaultChannelBoxBgOpacity) {
                cfg.channelBoxBgOpacity = config::kDefaultChannelBoxBgOpacity;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset ChannelBoxBgOpacity -> %d%%", cfg.channelBoxBgOpacity);
        }
        if (sliderFloatWithArrows("##ChannelBoxScaleSlider", cfg.channelBoxScale,
                                  config::kMinSpeakerListScale, config::kMaxSpeakerListScale,
                                  0.01f, "%.2fx", chSliderW, chScLbl) && !layout.measuring()) {
            dirty = true;
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(loc.tr(TextKey::ResetButton)) + "##ResetChannelBoxScale").c_str()) && !layout.measuring()) {
            if (cfg.channelBoxScale != config::kDefaultSpeakerListScale) {
                cfg.channelBoxScale = config::kDefaultSpeakerListScale;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset ChannelBoxScale -> %.2f", cfg.channelBoxScale);
        }
        if (ImGui::Button(loc.tr(TextKey::ResetChannelBoxPosition)) && !layout.measuring()) {
            cfg.channelBoxX = -1.0f;
            cfg.channelBoxY = -1.0f;
            HudOverlay::instance().requestResetChannelBoxPosition();
            dirty = true;
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset ChannelBoxPosition (above the microphone)");
        }
        ImGui::EndDisabled();
        if (extraRight) {
            extraRight(layout);
        }
    }
    ImGui::EndGroup();
    const ImVec2 rightSize = ImGui::GetItemRectSize();
    if (unboundedWidth) {
        if (layout.mode() == MeasureMode::MeasureMin) {
            generalRightMinW_ = rightSize.x;
        } else {
            generalRightPrefW_ = rightSize.x;
        }
    } else if (!layout.measuring()) {
        lastGeneralRightW_ = rightSize.x;
    }

    const float colMaxH = (std::max)(leftSize.y, rightSize.y);
    if (!layout.measuring()) {
        const float divScreenX = winLeftScreenX + startLocalX + rightStartOffset - colGap * 0.5f;
        const ImU32 sepCol = ImGui::GetColorU32(ImGuiCol_Separator);
        ImGui::GetWindowDrawList()->AddLine(
            ImVec2(divScreenX, topScreenY),
            ImVec2(divScreenX, topScreenY + colMaxH),
            sepCol,
            1.0f);
        const float sepStartX = winLeftScreenX + startLocalX;
        const float sepWidth  = (std::max)(0.0f, divScreenX - sepStartX);
        layout.drawColumnSeparatorLine(sepStartX, sepY1, sepWidth);
        layout.drawColumnSeparatorLine(sepStartX, sepY2, sepWidth);
        layout.drawColumnSeparatorLine(divScreenX + colGap * 0.5f, sepRightY, rightSize.x);
    }

    ImGui::SetCursorPos(ImVec2(startLocalX, startLocalY + colMaxH));
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
}

void ConfigMenu::renderAudioTab(config::ClientConfig& cfg,
                                Localization& loc,
                                MenuLayout& layout,
                                bool& dirty) {
    ImGui::Spacing();
    const auto& style = ImGui::GetStyle();
    if (ImGui::Checkbox(loc.tr(TextKey::SoundEnable), &cfg.soundEnable) && !layout.measuring()) {
        dirty = true;
    }

    const char* masterLbl = loc.tr(TextKey::SoundVolume);
    const float masterReserve =
        (masterLbl && masterLbl[0] != '\0') ? (style.ItemInnerSpacing.x + ImGui::CalcTextSize(masterLbl).x) : 0.0f;
    if (sliderIntWithArrows("##SoundVolume", cfg.soundVolume, 0, 100, 1, "%d%%",
                            layout.flexWidth(140.0f, 280.0f, masterReserve), masterLbl) && !layout.measuring()) {
        dirty = true;
    }

    const char* resetLbl = loc.tr(TextKey::ResetButton);
    const float resetBtnReserve = style.ItemSpacing.x + ImGui::CalcTextSize(resetLbl).x + style.FramePadding.x * 2.0f;

    ImGui::Spacing();
    ImGui::TextUnformatted(loc.tr(TextKey::LocalVolumeLabel));
    if (sliderIntWithArrows("##LocalVolume", cfg.localVolume, 0, config::kMaxChannelVolume, 1, "%d%%",
                            layout.flexWidth(140.0f, 280.0f, resetBtnReserve)) && !layout.measuring()) {
        dirty = true;
    }
    ImGui::SameLine();
    if (ImGui::Button((std::string(resetLbl) + "##ResetLocalVolume").c_str()) && !layout.measuring()) {
        if (cfg.localVolume != config::kDefaultLocalVolume) {
            cfg.localVolume = config::kDefaultLocalVolume;
            dirty = true;
        }
    }

    ImGui::TextUnformatted(loc.tr(TextKey::GlobalVolumeLabel));
    if (sliderIntWithArrows("##GlobalVolume", cfg.globalVolume, 0, config::kMaxChannelVolume, 1, "%d%%",
                            layout.flexWidth(140.0f, 280.0f, resetBtnReserve)) && !layout.measuring()) {
        dirty = true;
    }
    ImGui::SameLine();
    if (ImGui::Button((std::string(resetLbl) + "##ResetGlobalVolume").c_str()) && !layout.measuring()) {
        if (cfg.globalVolume != config::kDefaultGlobalVolume) {
            cfg.globalVolume = config::kDefaultGlobalVolume;
            dirty = true;
        }
    }

    ImGui::Spacing();
    if (ImGui::Checkbox(loc.tr(TextKey::SoundBalancer), &cfg.soundBalancer) && !layout.measuring()) {
        dirty = true;
    }
    if (ImGui::Checkbox(loc.tr(TextKey::SoundFilter), &cfg.soundFilter) && !layout.measuring()) {
        dirty = true;
    }
    if (ImGui::Checkbox(loc.tr(TextKey::SoundNoiseSuppress), &cfg.soundNoiseSuppress) && !layout.measuring()) {
        dirty = true;
    }
    if (!layout.measuring() && ImGui::IsItemHovered()) {
        setWrappedTooltip(loc.tr(TextKey::SoundNoiseSuppressTip));
    }
    if (ImGui::Checkbox(loc.tr(TextKey::SoundLoudGuard), &cfg.soundLoudGuard) && !layout.measuring()) {
        dirty = true;
    }
    if (!layout.measuring() && ImGui::IsItemHovered()) {
        setWrappedTooltip(loc.tr(TextKey::SoundLoudGuardTip));
    }
    if (ImGui::Checkbox(loc.tr(TextKey::SoundRealistic3d), &cfg.soundRealistic3d) && !layout.measuring()) {
        dirty = true;
    }
    if (!layout.measuring() && ImGui::IsItemHovered()) {
        setWrappedTooltip(loc.tr(TextKey::SoundRealistic3dTip));
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    auto& playback = audio::PlaybackEngine::instance();
    bool deafened = playback.isDeafened();
    if (ImGui::Checkbox(loc.tr(TextKey::DeafenEnable), &deafened) && !layout.measuring()) {
        playback.setDeafened(deafened, "menu");
    }

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s:", loc.tr(TextKey::DeafenHotkeyLabel));
    ImGui::SameLine();
    const std::string deafenKeyLabel = capturingDeafenHotkey_
        ? std::string(loc.tr(TextKey::HotkeyPressAny))
        : (cfg.deafenHotkey == 0
               ? std::string(loc.tr(TextKey::DeafenHotkeyNone))
               : config::formatVirtualKeyName(cfg.deafenHotkey));
    const char* longestDeafenKeyLbl = layout.longestText(
        deafenKeyLabel.c_str(),
        {loc.tr(TextKey::HotkeyPressAny), loc.tr(TextKey::DeafenHotkeyNone),
         "Mouse Mid", "CapsLock", "PageDown", "Backspace"});
    const float deafenBtnW =
        (std::max)(160.0f, ImGui::CalcTextSize(longestDeafenKeyLbl).x + style.FramePadding.x * 2.0f);
    if (ImGui::Button((deafenKeyLabel + "##DeafenHotkeyBtn").c_str(), ImVec2(deafenBtnW, 0.0f)) && !layout.measuring()) {
        capturingDeafenHotkey_ = true;
        capturingHotkey_ = false;
        deafenHotkeyMenuConflict_ = false;
    }
    ImGui::SameLine();
    if (ImGui::Button((std::string(loc.tr(TextKey::DeafenHotkeyClear)) + "##DeafenHotkeyClear").c_str()) && !layout.measuring()) {
        capturingDeafenHotkey_ = false;
        deafenHotkeyMenuConflict_ = false;
        if (cfg.deafenHotkey != 0) {
            cfg.deafenHotkey = 0;
            dirty = true;
        }
    }
    if (layout.visible(deafenHotkeyMenuConflict_)) {
        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.30f, 1.0f), "%s", loc.tr(TextKey::DeafenHotkeyMenuConflict));
    }
    const bool hasVoiceConflict =
        cfg.deafenHotkey != 0 && cfg.deafenHotkey <= 0xFEu &&
        audio::CaptureEngine::instance().hasActivationKey(static_cast<std::uint8_t>(cfg.deafenHotkey));
    if (layout.visible(hasVoiceConflict)) {
        const std::string actualVk = config::formatVirtualKeyName(hasVoiceConflict ? cfg.deafenHotkey : 0x7Au);
        const char* vkText = layout.longestText(
            actualVk.c_str(),
            {"Mouse Mid", "CapsLock", "PageDown", "Backspace", "Key 0xFF"});
        ImGui::TextColored(
            ImVec4(1.0f, 0.35f, 0.30f, 1.0f),
            loc.tr(TextKey::DeafenHotkeyVoiceConflict),
            vkText);
    }
}

void ConfigMenu::renderMicrophoneTab(config::ClientConfig& cfg,
                                     Localization& loc,
                                     MenuLayout& layout,
                                     bool& dirty) {
    const auto& voiceClient = net::VoiceClient::instance();
    // Offline every mode can be picked (it is a saved preference). Connected, the server decides per
    // player: legacy servers cannot block toggle, and only 1.6.0+ servers can allow voice detection.
    const bool connected     = voiceClient.isVoiceConnected();
    const bool toggleAllowed = !connected || !voiceClient.isServerPlus() || voiceClient.isAllowToggleMode();
    const bool voiceAllowed  = !connected || voiceClient.isAllowVoiceDetection();
    renderMicrophoneTabWithLayout(cfg, loc, toggleAllowed, voiceAllowed, layout, dirty);
}

void ConfigMenu::renderMicrophoneTabWithState(config::ClientConfig& cfg,
                                              Localization& loc,
                                              bool toggleAllowed,
                                              bool voiceAllowed,
                                              bool& dirty) {
    MenuLayout normalLayout(MeasureMode::Normal);
    renderMicrophoneTabWithLayout(cfg, loc, toggleAllowed, voiceAllowed, normalLayout, dirty);
}

namespace {

// Channels each key opens: learned in this session, else the server's key bindings, else what was
// remembered for this server (seeded from [voice_key_channels] when the server changes).
std::vector<net::KeyStreamInfo> effectiveKeyStreams(const config::ClientConfig&) {
    return net::VoiceClient::instance().keyStreamsSnapshot();
}

} // namespace

void ConfigMenu::renderMicrophoneTabWithLayout(config::ClientConfig& cfg,
                                               Localization& loc,
                                               bool toggleAllowed,
                                               bool voiceAllowed,
                                               MenuLayout& layout,
                                               bool& dirty) {
    ImGui::Spacing();
    auto& capture = audio::CaptureEngine::instance();

    // The settings rows form a group; "Voice keys on this server" uses the free space to their right.
    const ImVec2 settingsStart = ImGui::GetCursorScreenPos();
    const float  settingsRight = settingsStart.x + ImGui::GetContentRegionAvail().x;
    ImGui::BeginGroup();

    if (ImGui::Checkbox(loc.tr(TextKey::MicroEnable), &cfg.microEnable) && !layout.measuring()) {
        dirty = true;
    }

    const auto& style = ImGui::GetStyle();
    auto fitRowItemWidth = [&](const char* rightLabel, float extraRightW) noexcept -> float {
        const float lblW = (rightLabel && rightLabel[0] != '\0')
            ? (style.ItemInnerSpacing.x + ImGui::CalcTextSize(rightLabel).x)
            : 0.0f;
        return layout.flexWidth(140.0f, 300.0f, lblW + extraRightW);
    };

    // Toggle and voice detection each need the server's permission for this player; a mode it does
    // not allow shows push-to-talk here without overwriting the saved choice (other servers may allow it).
    const char* talkModeLabels[3] = {
        loc.tr(TextKey::TalkModePush),
        loc.tr(TextKey::TalkModeToggle),
        loc.tr(TextKey::TalkModeVoice)
    };
    const bool modeAllowed[3] = {true, toggleAllowed, voiceAllowed};
    int effectiveModeIdx = 0;
    if (toggleAllowed && cfg.talkMode == config::TalkMode::Toggle) {
        effectiveModeIdx = 1;
    } else if (voiceAllowed && cfg.talkMode == config::TalkMode::VoiceActivation) {
        effectiveModeIdx = 2;
    }
    const bool savedModeAllowed =
        cfg.talkMode == config::TalkMode::PushToTalk || effectiveModeIdx != 0;
    ImGui::SetNextItemWidth(fitRowItemWidth(loc.tr(TextKey::TalkModeLabel), 0.0f));
    if (ImGui::BeginCombo(loc.tr(TextKey::TalkModeLabel),
                          layout.longestText(talkModeLabels[effectiveModeIdx],
                                             {talkModeLabels[0], talkModeLabels[1], talkModeLabels[2]})) &&
        !layout.measuring()) {
        const bool pttSelected = (effectiveModeIdx == 0);
        if (ImGui::Selectable(talkModeLabels[0], pttSelected) && savedModeAllowed &&
            cfg.talkMode != config::TalkMode::PushToTalk) {
            cfg.talkMode = config::TalkMode::PushToTalk;
            dirty = true;
        }
        if (pttSelected) {
            ImGui::SetItemDefaultFocus();
        }

        constexpr config::TalkMode kOtherModes[2] = {config::TalkMode::Toggle, config::TalkMode::VoiceActivation};
        for (int m = 0; m < 2; ++m) {
            const int idx = m + 1;
            const bool selected = (effectiveModeIdx == idx);
            ImGui::BeginDisabled(!modeAllowed[idx]);
            if (ImGui::Selectable(talkModeLabels[idx], selected) && modeAllowed[idx]) {
                cfg.talkMode = kOtherModes[m];
                dirty = true;
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
            ImGui::EndDisabled();
            if (!modeAllowed[idx] && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("%s", loc.tr(TextKey::TalkModeDisabledByServerTip));
            } else if (idx == 2 && ImGui::IsItemHovered()) {
                setWrappedTooltip(loc.tr(TextKey::VoiceActivationHint));
            }
        }
        ImGui::EndCombo();
    }
    if (!layout.measuring() && !savedModeAllowed && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", loc.tr(TextKey::TalkModeDisabledByServerTip));
    }

    if (layout.visible(effectiveModeIdx == 0)) {
        ImGui::Indent(12.0f);
        const char* pttLbl = loc.tr(TextKey::PttReleaseDelay);
        const char* pttResetLbl = loc.tr(TextKey::ResetButton);
        const float pttResetW =
            style.ItemSpacing.x + ImGui::CalcTextSize(pttResetLbl).x + style.FramePadding.x * 2.0f;
        float pttSec = static_cast<float>(cfg.pttReleaseDelayMs) / 1000.0f;
        if (sliderFloatWithArrows("##PttReleaseDelay", pttSec, 0.0f,
                                  static_cast<float>(kMaxPttReleaseDelayMs) / 1000.0f, 0.01f, "%.2f s",
                                  fitRowItemWidth(pttLbl, pttResetW), pttLbl) &&
            !layout.measuring()) {
            cfg.pttReleaseDelayMs = std::clamp(static_cast<int>(std::lround(pttSec * 1000.0f)), 0, kMaxPttReleaseDelayMs);
            dirty = true;
        }
        if (!layout.measuring() && ImGui::IsItemHovered()) {
            setWrappedTooltip(loc.tr(TextKey::PttReleaseDelayTip));
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(pttResetLbl) + "##ResetPttReleaseDelay").c_str()) && !layout.measuring()) {
            if (cfg.pttReleaseDelayMs != kDefaultPttReleaseDelayMs) {
                cfg.pttReleaseDelayMs = kDefaultPttReleaseDelayMs;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset PttReleaseDelay -> %d ms", cfg.pttReleaseDelayMs);
        }
        ImGui::Unindent(12.0f);
    }

    if (layout.visible(effectiveModeIdx == 2)) {
        ImGui::Indent(12.0f);
        const char* vadResetLbl = loc.tr(TextKey::ResetButton);
        const float vadResetBtnW =
            style.ItemSpacing.x + ImGui::CalcTextSize(vadResetLbl).x + style.FramePadding.x * 2.0f;
        // Calibration: its button shows the steps and the result, at a fixed width so the row never moves.
        const int calPhase = capture.vadCalibrationPhase();
        if (!layout.measuring()) {
            if (calPhase == audio::CaptureEngine::kVadCalDone) {
                calShownResult_ = capture.vadCalibrationResult();
                if (calShownResult_ >= 0 && cfg.voiceActivationSensitivity != calShownResult_) {
                    cfg.voiceActivationSensitivity = calShownResult_;
                    dirty = true;
                }
                calResultKind_ = 1;
                calResultUntil_ = ImGui::GetTime() + 3.0;
                capture.acknowledgeVadCalibration();
            } else if (calPhase == audio::CaptureEngine::kVadCalNoVoice) {
                calResultKind_ = 2;
                calResultUntil_ = ImGui::GetTime() + 3.0;
                capture.acknowledgeVadCalibration();
            }
        }
        char calSilence[64];
        char calSpeak[64];
        char calDone[64];
        std::snprintf(calSilence, sizeof(calSilence), loc.tr(TextKey::VadCalibrateSilenceFmt), 3);
        std::snprintf(calSpeak, sizeof(calSpeak), loc.tr(TextKey::VadCalibrateSpeakFmt), 4);
        std::snprintf(calDone, sizeof(calDone), loc.tr(TextKey::VadCalibrateDoneFmt), 100);
        float calTextW = ImGui::CalcTextSize(loc.tr(TextKey::VadCalibrate)).x;
        for (const char* s : {static_cast<const char*>(calSilence), static_cast<const char*>(calSpeak),
                              static_cast<const char*>(calDone), loc.tr(TextKey::VadCalibrateFailed)}) {
            calTextW = (std::max)(calTextW, ImGui::CalcTextSize(s).x);
        }
        const float calBtnW = calTextW + style.FramePadding.x * 2.0f;
        const char* sensLbl = loc.tr(TextKey::VoiceActivationSensitivity);
        if (sliderIntWithArrows("##VoiceActivationSensitivity", cfg.voiceActivationSensitivity, 0, 100, 1, "%d",
                                fitRowItemWidth(sensLbl, vadResetBtnW + style.ItemSpacing.x + calBtnW), sensLbl) &&
            !layout.measuring()) {
            dirty = true;
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(vadResetLbl) + "##ResetVoiceActivationSensitivity").c_str()) &&
            !layout.measuring()) {
            if (cfg.voiceActivationSensitivity != kDefaultVoiceActivationSensitivity) {
                cfg.voiceActivationSensitivity = kDefaultVoiceActivationSensitivity;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset VoiceActivationSensitivity -> %d", cfg.voiceActivationSensitivity);
        }
        {
            const int phaseNow = capture.vadCalibrationPhase();
            const bool running = phaseNow == audio::CaptureEngine::kVadCalSilence ||
                                 phaseNow == audio::CaptureEngine::kVadCalSpeech;
            char calLabel[96];
            if (phaseNow == audio::CaptureEngine::kVadCalSilence) {
                std::snprintf(calLabel, sizeof(calLabel), loc.tr(TextKey::VadCalibrateSilenceFmt),
                              (std::max)(1, capture.vadCalibrationSecondsLeft()));
            } else if (phaseNow == audio::CaptureEngine::kVadCalSpeech) {
                std::snprintf(calLabel, sizeof(calLabel), loc.tr(TextKey::VadCalibrateSpeakFmt),
                              (std::max)(1, capture.vadCalibrationSecondsLeft()));
            } else if (calResultKind_ == 1 && ImGui::GetTime() < calResultUntil_) {
                std::snprintf(calLabel, sizeof(calLabel), loc.tr(TextKey::VadCalibrateDoneFmt), calShownResult_);
            } else if (calResultKind_ == 2 && ImGui::GetTime() < calResultUntil_) {
                std::snprintf(calLabel, sizeof(calLabel), "%s", loc.tr(TextKey::VadCalibrateFailed));
            } else {
                std::snprintf(calLabel, sizeof(calLabel), "%s", loc.tr(TextKey::VadCalibrate));
            }
            ImGui::SameLine();
            if (ImGui::Button((std::string(calLabel) + "###VadCalibrate").c_str(), ImVec2(calBtnW, 0.0f)) &&
                !layout.measuring()) {
                if (running) {
                    capture.cancelVadCalibration();
                    SVPLUS_LOG_INF_CAT("ui", "Clicked Calibrate voice detection (cancel)");
                } else {
                    calResultKind_ = 0;
                    capture.startVadCalibration();
                    SVPLUS_LOG_INF_CAT("ui", "Clicked Calibrate voice detection");
                }
            }
            if (!layout.measuring() && ImGui::IsItemHovered()) {
                setWrappedTooltip(loc.tr(TextKey::VadCalibrateTip));
            }
        }
        const char* holdLbl = loc.tr(TextKey::VoiceActivationHold);
        float holdSec = static_cast<float>(cfg.voiceActivationHoldMs) / 1000.0f;
        if (sliderFloatWithArrows("##VoiceActivationHold", holdSec,
                                  static_cast<float>(kMinVoiceActivationHoldMs) / 1000.0f,
                                  static_cast<float>(kMaxVoiceActivationHoldMs) / 1000.0f, 0.01f, "%.2f s",
                                  fitRowItemWidth(holdLbl, vadResetBtnW), holdLbl) &&
            !layout.measuring()) {
            cfg.voiceActivationHoldMs = std::clamp(static_cast<int>(std::lround(holdSec * 1000.0f)),
                                                   kMinVoiceActivationHoldMs, kMaxVoiceActivationHoldMs);
            dirty = true;
        }
        if (!layout.measuring() && ImGui::IsItemHovered()) {
            setWrappedTooltip(loc.tr(TextKey::VoiceActivationHoldTip));
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(vadResetLbl) + "##ResetVoiceActivationHold").c_str()) && !layout.measuring()) {
            if (cfg.voiceActivationHoldMs != kDefaultVoiceActivationHoldMs) {
                cfg.voiceActivationHoldMs = kDefaultVoiceActivationHoldMs;
                dirty = true;
            }
            SVPLUS_LOG_INF_CAT("ui", "Clicked Reset VoiceActivationHold -> %d ms", cfg.voiceActivationHoldMs);
        }

        // The player picks the key per server (no automatic pick: with several channels it would
        // be a guess, an admin key for example). Only keys that opened a voice channel in this
        // session are offered, named with their channels; a key used for something else (a menu)
        // never is. The saved key keeps working before it is used again.
        std::vector<std::uint8_t> keys;
        if (!layout.measuring()) {
            for (const std::uint8_t vk : capture.registeredKeysSnapshot()) {
                if (static_cast<std::uint32_t>(vk) != cfg.menuHotkey) {
                    keys.push_back(vk);
                }
            }
        }
        const std::vector<net::KeyStreamInfo> learned =
            layout.measuring() ? std::vector<net::KeyStreamInfo>{} : effectiveKeyStreams(cfg);
        auto keyLabel = [&learned](std::uint8_t vk) {
            std::string label = config::formatVirtualKeyName(vk);
            const auto it = std::find_if(learned.begin(), learned.end(),
                                         [vk](const net::KeyStreamInfo& k) { return k.vk == vk; });
            if (it != learned.end() && it->state == net::KeyStreamInfo::State::Streams && !it->streams.empty()) {
                label += " - ";
                for (std::size_t s = 0; s < it->streams.size(); ++s) {
                    label += (s > 0) ? ", " : "";
                    label += it->streams[s].name.empty() ? std::string("-") : it->streams[s].name;
                }
            }
            return label;
        };
        auto hasChannel = [&learned](std::uint8_t vk) {
            const auto it = std::find_if(learned.begin(), learned.end(),
                                         [vk](const net::KeyStreamInfo& k) { return k.vk == vk; });
            return it != learned.end() && it->state == net::KeyStreamInfo::State::Streams;
        };
        const bool chosen = cfg.voiceActivationKey != 0u;
        const bool chosenRegistered =
            chosen && std::find(keys.begin(), keys.end(), cfg.voiceActivationKey) != keys.end();
        const char* keyLbl = loc.tr(TextKey::VoiceActivationKeyLabel);
        const float keyComboW = fitRowItemWidth(keyLbl, 0.0f);
        const float keyPreviewMaxW =
            (std::max)(40.0f, keyComboW - ImGui::GetFrameHeight() - style.FramePadding.x * 2.0f);
        const std::string chosenText = chosen
            ? fitUtf8TextToWidth(keyLabel(cfg.voiceActivationKey), keyPreviewMaxW)
            : std::string(loc.tr(TextKey::VoiceActivationKeyChoose));
        ImGui::SetNextItemWidth(keyComboW);
        if (ImGui::BeginCombo(keyLbl, layout.longestText(chosenText.c_str(), {loc.tr(TextKey::VoiceActivationKeyChoose), "PageDown"})) &&
            !layout.measuring()) {
            bool anyUnused = false;
            bool anyListed = false;
            for (const std::uint8_t vk : keys) {
                if (!hasChannel(vk)) {
                    const auto it = std::find_if(learned.begin(), learned.end(),
                                                 [vk](const net::KeyStreamInfo& k) { return k.vk == vk; });
                    anyUnused = anyUnused || it == learned.end() || it->state == net::KeyStreamInfo::State::Unknown;
                    continue;
                }
                anyListed = true;
                const bool selected = vk == cfg.voiceActivationKey;
                if (ImGui::Selectable((keyLabel(vk) + "##VadKey" + std::to_string(vk)).c_str(), selected) && !selected) {
                    const auto& samp = samp::SampBridge::instance();
                    cfg.voiceActivationKey = vk;
                    (void)cfg.setVoiceActivationKey(samp.getServerHostname(), samp.getServerEndpointKey(), vk);
                    dirty = true;
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            if (anyUnused || !anyListed) {
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + (std::max)(160.0f, keyComboW));
                ImGui::TextDisabled("%s", loc.tr(TextKey::VoiceActivationKeysHint));
                ImGui::PopTextWrapPos();
            }
            ImGui::EndCombo();
        }

        enum class VadState { NoKeys, ChooseKey, KeyMissing, Waiting, Detected };
        VadState vadState = VadState::Waiting;
        if (!layout.measuring()) {
            if (keys.empty()) {
                vadState = VadState::NoKeys;
            } else if (!chosen) {
                vadState = VadState::ChooseKey;
            } else if (!chosenRegistered) {
                vadState = VadState::KeyMissing;
            } else if (capture.voiceDetected() && capture.isTransmitting()) {
                vadState = VadState::Detected;
            }
        }
        const char* vadStatus = loc.tr(TextKey::VoiceActivationWaiting);
        switch (vadState) {
            case VadState::NoKeys:     vadStatus = loc.tr(TextKey::VoiceActivationNoKeys); break;
            case VadState::ChooseKey:  vadStatus = loc.tr(TextKey::VoiceActivationChooseKey); break;
            case VadState::KeyMissing: vadStatus = loc.tr(TextKey::VoiceActivationKeyMissing); break;
            case VadState::Detected:   vadStatus = loc.tr(TextKey::VoiceActivationDetected); break;
            case VadState::Waiting:    break;
        }
        const char* vadStatusForSize = layout.longestText(
            vadStatus,
            {loc.tr(TextKey::VoiceActivationNoKeys), loc.tr(TextKey::VoiceActivationDetected),
             loc.tr(TextKey::VoiceActivationWaiting), loc.tr(TextKey::VoiceActivationChooseKey),
             loc.tr(TextKey::VoiceActivationKeyMissing)});
        const bool vadWarning = vadState == VadState::NoKeys || vadState == VadState::ChooseKey ||
                                vadState == VadState::KeyMissing;
        const ImVec4 vadCol = vadWarning ? ImVec4(0.95f, 0.70f, 0.30f, 1.0f)
                                         : (vadState == VadState::Detected ? ImVec4(0.40f, 0.85f, 0.45f, 1.0f)
                                                                           : ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        // Status beside the key list (one row less, so the tab still fits a 768 px high screen).
        ImGui::PushStyleColor(ImGuiCol_Text, vadCol);
        layout.sameLineWrappedText(layout.measuring() ? vadStatusForSize : vadStatus, 140.0f, false);
        ImGui::PopStyleColor();
        // Keep the row as wide as its longest status (up to the 340 px the preferred width reserves
        // for a side note), so the key box beside the settings does not move each time the status
        // changes (waiting / voice detected).
        if (!layout.measuring()) {
            float longestW = 0.0f;
            for (const TextKey k : {TextKey::VoiceActivationNoKeys, TextKey::VoiceActivationDetected,
                                    TextKey::VoiceActivationWaiting, TextKey::VoiceActivationChooseKey,
                                    TextKey::VoiceActivationKeyMissing}) {
                longestW = (std::max)(longestW, ImGui::CalcTextSize(loc.tr(k)).x);
            }
            longestW = (std::min)(longestW, 338.0f);
            const ImVec2 statusSize = ImGui::GetItemRectSize();
            if (statusSize.y < ImGui::GetTextLineHeight() * 1.5f && longestW > statusSize.x) {
                ImGui::SameLine(0.0f, 0.0f);
                ImGui::Dummy(ImVec2((std::max)(0.0f, (std::min)(longestW - statusSize.x, ImGui::GetContentRegionAvail().x)), 1.0f));
            }
        }
        ImGui::Unindent(12.0f);
    }

    if (!layout.measuring()) {
        static double s_lastUiDevRefresh = 0.0;
        const double uiNow = ImGui::GetTime();
        if (uiNow - s_lastUiDevRefresh >= 1.5) {
            s_lastUiDevRefresh = uiNow;
            capture.requestRefreshDevices();
        }
    }

    decltype(capture.devicesSnapshot()) devices{};
    if (!layout.measuring()) {
        devices = capture.devicesSnapshot();
    }
    std::string fullDevName = cfg.microDevice;
    if (fullDevName.empty()) {
        fullDevName = loc.tr(TextKey::MicroDeviceDefault);
    }

    const char* resetDevLabel = loc.tr(TextKey::MicroResetDevice);
    const float resetDevBtnW =
        style.ItemSpacing.x + ImGui::CalcTextSize(resetDevLabel).x + style.FramePadding.x * 2.0f;
    const float devComboW = fitRowItemWidth(loc.tr(TextKey::MicroDevice), resetDevBtnW);
    const float devPreviewMaxW = (std::max)(40.0f, devComboW - ImGui::GetFrameHeight() - style.FramePadding.x * 2.0f);
    const std::string fittedDevName = fitUtf8TextToWidth(fullDevName, devPreviewMaxW);

    ImGui::SetNextItemWidth(devComboW);
    if (ImGui::BeginCombo(loc.tr(TextKey::MicroDevice), fittedDevName.c_str()) && !layout.measuring()) {
        if (ImGui::Selectable(loc.tr(TextKey::MicroDeviceDefault), cfg.microDevice.empty())) {
            cfg.microDevice.clear();
            capture.requestSelectDevice("");
            dirty = true;
        }
        for (const auto& d : devices) {
            const bool selected = (cfg.microDevice == d.name);
            if (ImGui::Selectable(d.name.c_str(), selected)) {
                cfg.microDevice = d.name;
                capture.requestSelectDevice(d.name);
                dirty = true;
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (!layout.measuring() && fittedDevName != fullDevName && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", fullDevName.c_str());
    }
    ImGui::SameLine();
    if (ImGui::Button(resetDevLabel) && !layout.measuring()) {
        capture.requestRefreshDevices();
        capture.requestSelectDevice(cfg.microDevice);
    }

    const char* resetGainLbl = loc.tr(TextKey::ResetButton);
    const float resetGainBtnW =
        style.ItemSpacing.x + ImGui::CalcTextSize(resetGainLbl).x + style.FramePadding.x * 2.0f;
    const float gainW = fitRowItemWidth(loc.tr(TextKey::MicroVolume), resetGainBtnW);
    if (sliderIntWithArrows("##MicroGain", cfg.microGain, 0, config::kMaxMicroGain, 1, "%d%%", gainW,
                            loc.tr(TextKey::MicroVolume)) && !layout.measuring()) {
        dirty = true;
    }
    ImGui::SameLine();
    if (ImGui::Button((std::string(resetGainLbl) + "##ResetMicroGain").c_str()) && !layout.measuring()) {
        if (cfg.microGain != config::kDefaultMicroGain) {
            cfg.microGain = config::kDefaultMicroGain;
            dirty = true;
        }
    }
    if (ImGui::Checkbox(loc.tr(TextKey::MicroNoiseSuppress), &cfg.microNoiseSuppress) && !layout.measuring()) {
        dirty = true;
    }
    if (ImGui::Checkbox(loc.tr(TextKey::MicroBeep), &cfg.microBeep) && !layout.measuring()) {
        dirty = true;
    }
    if (!layout.measuring() && ImGui::IsItemHovered()) {
        setWrappedTooltip(loc.tr(TextKey::MicroBeepTip));
    }
    ImGui::EndGroup();

    // Voice keys the server gave this player, with the channels each one opened in this session. Drawn
    // in the space right of the group; the preferred width reserves that space (so the box shows in
    // every language on a wide enough screen), the minimum width does not (hidden on narrow windows).
    constexpr float kKeyBoxGap  = 28.0f;
    constexpr float kKeyBoxMinW = 300.0f;
    constexpr float kKeyBoxMaxW = 520.0f;
    // The widest row (key, channel, kind and the voice detection tag) sets the width the preferred
    // measure reserves, so nothing is cut; the measure repeats every 250 ms and follows new channels.
    const bool keyBoxLive = layout.mode() == MeasureMode::MeasurePreferred || !layout.measuring();
    std::vector<std::uint8_t> boxKeys;
    std::vector<net::KeyStreamInfo> boxLearned;
    std::uint8_t boxVoiceKey = 0;
    float keyColW = 0.0f;
    float keyBoxContentW = kKeyBoxMinW;
    if (keyBoxLive) {
        for (const std::uint8_t vk : capture.registeredKeysSnapshot()) {
            if (static_cast<std::uint32_t>(vk) != cfg.menuHotkey) {
                boxKeys.push_back(vk);
            }
        }
        boxLearned = effectiveKeyStreams(cfg);
        boxVoiceKey = (voiceAllowed && cfg.talkMode == config::TalkMode::VoiceActivation)
                          ? capture.voiceActivationKeyInUse()
                          : std::uint8_t{0};
        keyColW = ImGui::CalcTextSize("W").x;
        for (const std::uint8_t vk : boxKeys) {
            keyColW = (std::max)(keyColW, ImGui::CalcTextSize(config::formatVirtualKeyName(vk).c_str()).x);
        }
        keyColW += style.ItemSpacing.x * 2.0f;
        const float tagW = 8.0f + ImGui::CalcTextSize(loc.tr(TextKey::VoiceKeysVoiceTag)).x;
        float rowsW = ImGui::CalcTextSize(loc.tr(TextKey::VoiceKeysTitle)).x;
        for (const std::uint8_t vk : boxKeys) {
            const auto it = std::find_if(boxLearned.begin(), boxLearned.end(),
                                         [vk](const net::KeyStreamInfo& k) { return k.vk == vk; });
            const float voiceW = (vk == boxVoiceKey) ? tagW : 0.0f;
            if (it == boxLearned.end() || it->state != net::KeyStreamInfo::State::Streams || it->streams.empty()) {
                const bool unused = it == boxLearned.end() || it->state == net::KeyStreamInfo::State::Unknown;
                rowsW = (std::max)(rowsW, keyColW + voiceW +
                    ImGui::CalcTextSize(loc.tr(unused ? TextKey::VoiceKeysUnused : TextKey::VoiceKeysNoStream)).x);
            } else {
                for (std::size_t si = 0; si < it->streams.size(); ++si) {
                    const auto& tag = it->streams[si];
                    char kindBuf[64];
                    std::snprintf(kindBuf, sizeof(kindBuf), "(%s)",
                                  loc.tr(tag.kind != 0u ? TextKey::StreamKindLocal : TextKey::StreamKindGlobal));
                    rowsW = (std::max)(rowsW, keyColW + ImGui::CalcTextSize(tag.name.empty() ? "-" : tag.name.c_str()).x +
                                                  6.0f + ImGui::CalcTextSize(kindBuf).x + (si == 0 ? voiceW : 0.0f));
                }
            }
        }
        keyBoxContentW = std::clamp(rowsW + style.WindowPadding.x * 2.0f + style.ScrollbarSize, kKeyBoxMinW, kKeyBoxMaxW);
    }
    if (layout.mode() == MeasureMode::MeasurePreferred) {
        ImGui::SameLine(0.0f, 0.0f);
        ImGui::Dummy(ImVec2(kKeyBoxGap + keyBoxContentW, 1.0f));
    }
    if (!layout.measuring()) {
        const ImVec2 settingsMax = ImGui::GetItemRectMax();
        const ImVec2 afterSettings = ImGui::GetCursorScreenPos();
        const float freeW = settingsRight - settingsMax.x - kKeyBoxGap;
        const float boxH  = settingsMax.y - settingsStart.y;
        if (freeW >= kKeyBoxMinW && boxH > ImGui::GetFrameHeight() * 3.0f) {
            const float boxW = (std::min)(freeW, (std::max)(keyBoxContentW, 460.0f));
            ImGui::SetCursorScreenPos(ImVec2(settingsRight - boxW, settingsStart.y));
            if (layout.beginListChild("##VoiceKeysBox", boxW, boxH, true)) {
                ImGui::TextUnformatted(loc.tr(TextKey::VoiceKeysTitle));
                if (ImGui::IsItemHovered()) {
                    setWrappedTooltip(loc.tr(TextKey::VoiceKeysTip));
                }
                ImGui::Separator();
                const std::vector<std::uint8_t>& keys = boxKeys;
                const std::vector<net::KeyStreamInfo>& learned = boxLearned;
                const std::uint8_t voiceKey = boxVoiceKey;
                bool anyKey = false;
                for (const std::uint8_t vk : keys) {
                    if (static_cast<std::uint32_t>(vk) == cfg.menuHotkey) {
                        continue;
                    }
                    anyKey = true;
                    ImGui::PushID(static_cast<int>(vk));
                    const std::string keyName = config::formatVirtualKeyName(vk);
                    const float rowX = ImGui::GetCursorPosX();
                    const auto it = std::find_if(learned.begin(), learned.end(),
                                                 [vk](const net::KeyStreamInfo& k) { return k.vk == vk; });
                    const auto voiceTag = [&]() {
                        if (vk == voiceKey) {
                            ImGui::SameLine(0.0f, 8.0f);
                            ImGui::TextColored(ImVec4(0.40f, 0.85f, 0.45f, 1.0f), "%s", loc.tr(TextKey::VoiceKeysVoiceTag));
                        }
                    };
                    if (it == learned.end() || it->state == net::KeyStreamInfo::State::Unknown ||
                        it->state == net::KeyStreamInfo::State::NoStream || it->streams.empty()) {
                        ImGui::TextUnformatted(keyName.c_str());
                        ImGui::SameLine(rowX + keyColW);
                        const bool unused = it == learned.end() || it->state == net::KeyStreamInfo::State::Unknown;
                        ImGui::TextDisabled("%s", loc.tr(unused ? TextKey::VoiceKeysUnused : TextKey::VoiceKeysNoStream));
                        voiceTag();
                    } else {
                        // One row per channel with the key on every row, so no channel ever shows
                        // without the key that opens it.
                        for (std::size_t s = 0; s < it->streams.size(); ++s) {
                            const auto& tag = it->streams[s];
                            ImGui::SetCursorPosX(rowX);
                            ImGui::TextUnformatted(keyName.c_str());
                            ImGui::SameLine(rowX + keyColW);
                            const std::uint32_t c = tag.color;
                            const ImVec4 col = (c & 0x00FFFFFFu) != 0u
                                ? ImVec4(static_cast<float>((c >> 16u) & 0xFFu) / 255.0f,
                                         static_cast<float>((c >> 8u) & 0xFFu) / 255.0f,
                                         static_cast<float>(c & 0xFFu) / 255.0f, 1.0f)
                                : ImGui::GetStyle().Colors[ImGuiCol_Text];
                            ImGui::TextColored(col, "%s", tag.name.empty() ? "-" : tag.name.c_str());
                            ImGui::SameLine(0.0f, 6.0f);
                            ImGui::TextDisabled("(%s)", loc.tr(tag.kind != 0u ? TextKey::StreamKindLocal
                                                                              : TextKey::StreamKindGlobal));
                            if (s == 0) {
                                voiceTag();
                            }
                        }
                    }
                    ImGui::PopID();
                }
                if (!anyKey) {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextDisabled("%s", loc.tr(TextKey::VoiceKeysEmpty));
                    ImGui::PopTextWrapPos();
                }
            }
            layout.endListChild();
            ImGui::SetCursorScreenPos(afterSettings);
        }
    }

    ImGui::Spacing();
    {
        const float meterW = layout.flexWidth(140.0f, 300.0f, 0.0f);
        const float level = layout.measuring() ? 0.0f : capture.currentInputLevel();
        // Voice detection: a dB scale (-60 .. 0 dBFS) so its threshold has room, a mark on that
        // threshold, and green while speech is detected. Otherwise the plain level as before.
        const bool voiceMeter = !layout.measuring() && effectiveModeIdx == 2;
        float frac = level;
        char overlay[32]{};
        if (voiceMeter) {
            const float rms = level / 3.2f; // currentInputLevel() = RMS * 3.2
            const float db = rms > 0.0f ? 20.0f * std::log10(rms) : -100.0f;
            frac = std::clamp((db + 60.0f) / 60.0f, 0.0f, 1.0f);
            if (db > -100.0f) {
                std::snprintf(overlay, sizeof(overlay), "%.0f dB", (std::max)(db, -60.0f));
            }
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, capture.voiceDetected()
                                                               ? ImVec4(0.32f, 0.85f, 0.45f, 1.0f)
                                                               : ImVec4(0.55f, 0.60f, 0.68f, 1.0f));
        }
        const float barY = ImGui::GetCursorPosY();
        ImGui::ProgressBar(frac, ImVec2(meterW, 18.0f), voiceMeter ? overlay : nullptr);
        if (voiceMeter) {
            ImGui::PopStyleColor();
            const float thresholdDb = audio::VoiceActivityGate::levelThresholdForSensitivity(cfg.voiceActivationSensitivity);
            const float markFrac = std::clamp((thresholdDb + 60.0f) / 60.0f, 0.0f, 1.0f);
            const ImVec2 mn = ImGui::GetItemRectMin();
            const ImVec2 mx = ImGui::GetItemRectMax();
            const float x = mn.x + (mx.x - mn.x) * markFrac;
            const ImU32 markCol = IM_COL32(245, 180, 60, 255);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddLine(ImVec2(x, mn.y - 2.0f), ImVec2(x, mx.y + 2.0f), markCol, 2.0f);
            dl->AddTriangleFilled(ImVec2(x - 5.0f, mn.y - 6.0f), ImVec2(x + 5.0f, mn.y - 6.0f), ImVec2(x, mn.y), markCol);
            if (ImGui::IsItemHovered()) {
                setWrappedTooltip(loc.tr(TextKey::MicroLevelVoiceTip));
            }
        }
        ImGui::SameLine(0.0f, style.ItemSpacing.x);
        // Centered on the bar (text on a framed line is drawn FramePadding.y lower).
        ImGui::SetCursorPosY(barY + (18.0f - ImGui::GetTextLineHeight()) * 0.5f - style.FramePadding.y);
        ImGui::TextUnformatted(loc.tr(TextKey::MicroTestLevel));
    }

    ImGui::Spacing();
    const bool micReadyForMonitor = cfg.microEnable && capture.hasMicrophone();
    if (!layout.measuring() && !micReadyForMonitor && capture.isMicMonitorEnabled()) {
        capture.setMicMonitorEnabled(false, !cfg.microEnable ? "micro_disabled" : "no_mic_device");
    }
    const bool monitoring = !layout.measuring() && capture.isMicMonitorEnabled();
    ImGui::BeginDisabled(!micReadyForMonitor && !monitoring);
    const char* listenLblActual = monitoring ? loc.tr(TextKey::MicroListenStop) : loc.tr(TextKey::MicroListenStart);
    const char* listenLblForSize = layout.longestText(
        listenLblActual, {loc.tr(TextKey::MicroListenStart), loc.tr(TextKey::MicroListenStop)});
    const float listenBtnW = ImGui::CalcTextSize(listenLblForSize).x + style.FramePadding.x * 2.0f;
    if (monitoring) {
        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.62f, 0.22f, 0.22f, 0.90f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.76f, 0.28f, 0.28f, 1.00f));
    }
    if (ImGui::Button(listenLblActual, ImVec2(listenBtnW, 0.0f)) && !layout.measuring()) {
        capture.setMicMonitorEnabled(!monitoring, "user");
    }
    if (monitoring) {
        ImGui::PopStyleColor(2);
    }
    ImGui::EndDisabled();
    if (!layout.measuring() && !micReadyForMonitor && !monitoring && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", loc.tr(TextKey::MicroListenDisabledTip));
    }

    layout.sameLineWrappedText(loc.tr(TextKey::MicroListenEchoTip), 160.0f, true);

    // Player voice effects (server-granted) and the listener-side opt-out
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    auto voiceFxName = [&loc](std::uint8_t id) -> const char* {
        if (id >= protocol::kVoiceEffectCount) {
            return "?";
        }
        return loc.tr(static_cast<TextKey>(static_cast<std::size_t>(TextKey::VoiceEffectNone) + id));
    };

    // The choice lasts for this session only (never saved) and the server resets it to None when it
    // blocks that effect or all effects, so the list always shows the server-confirmed choice.
    net::VoiceClient::VoiceEffectState fxState{};
    std::uint8_t chosenFx = 0u;
    bool         sampConnected = false;
    if (!layout.measuring()) {
        fxState       = net::VoiceClient::instance().voiceEffectState();
        chosenFx      = net::VoiceClient::instance().desiredVoiceEffect();
        sampConnected = samp::SampBridge::instance().isConnected();
    }
    const bool         canChoose = fxState.supported && fxState.allowed && !fxState.locked && sampConnected;
    const std::uint8_t shownFx   = fxState.locked ? fxState.current : chosenFx;

    ImGui::SetNextItemWidth(fitRowItemWidth(loc.tr(TextKey::VoiceEffectLabel), 0.0f));
    ImGui::BeginDisabled(!canChoose);
    if (ImGui::BeginCombo(loc.tr(TextKey::VoiceEffectLabel), voiceFxName(shownFx)) && !layout.measuring()) {
        for (std::uint8_t id = 0; id < protocol::kVoiceEffectCount; ++id) {
            const bool unlocked = protocol::IsVoiceEffectInMask(id, fxState.allowedMask);
            const bool selected = (id == shownFx);
            ImGui::BeginDisabled(!unlocked);
            if (ImGui::Selectable(voiceFxName(id), selected) && unlocked && canChoose) {
                net::VoiceClient::instance().setDesiredVoiceEffect(id);
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
            ImGui::EndDisabled();
            if (!unlocked && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("%s", loc.tr(TextKey::VoiceEffectNotUnlockedTip));
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();

    char lockedBuf[256]{};
    std::snprintf(lockedBuf, sizeof(lockedBuf), loc.tr(TextKey::VoiceEffectLockedFmt), voiceFxName(fxState.current));
    char hintBuf[256]{};
    std::snprintf(hintBuf, sizeof(hintBuf), loc.tr(TextKey::VoiceEffectTestHintFmt), loc.tr(TextKey::MicroListenStart));
    const char* fxStatus = hintBuf;
    if (!fxState.supported) {
        fxStatus = loc.tr(TextKey::VoiceEffectUnsupported);
    } else if (fxState.locked) {
        fxStatus = lockedBuf;
    } else if (!fxState.allowed) {
        fxStatus = loc.tr(TextKey::VoiceEffectNoPermission);
    }
    const char* fxStatusForSize = layout.longestText(
        fxStatus,
        {loc.tr(TextKey::VoiceEffectUnsupported), lockedBuf, loc.tr(TextKey::VoiceEffectNoPermission),
         loc.tr(TextKey::VoiceEffectNotUnlockedTip), hintBuf});
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    layout.wrappedText(fxStatusForSize, 160.0f, 420.0f);
    ImGui::PopStyleColor();

    if (ImGui::Checkbox(loc.tr(TextKey::VoiceEffectsDisableOthers), &cfg.disableOthersVoiceEffects) &&
        !layout.measuring()) {
        dirty = true;
    }
    if (!layout.measuring() && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", loc.tr(TextKey::VoiceEffectsDisableOthersTip));
    }
}

void ConfigMenu::renderBlacklistTabWithState(config::ClientConfig& cfg,
                                             Localization& loc,
                                             const BlacklistTabView& view,
                                             bool& dirty) {
    MenuLayout normalLayout(MeasureMode::Normal);
    renderBlacklistTabImpl(cfg, loc, view, nullptr, normalLayout, dirty);
}

void ConfigMenu::renderBlacklistTabWithLayout(config::ClientConfig& cfg,
                                              Localization& loc,
                                              const BlacklistTabView& view,
                                              MenuLayout& layout,
                                              bool& dirty) {
    renderBlacklistTabImpl(cfg, loc, view, nullptr, layout, dirty);
}

void ConfigMenu::renderBlacklistTabImpl(config::ClientConfig& cfg,
                                          Localization& loc,
                                          const BlacklistTabView& view,
                                          const std::vector<std::size_t>* precomputedNearbyOrder,
                                          MenuLayout& layout,
                                          bool& dirty) {
    const auto& style = ImGui::GetStyle();
    const float btnPadX = style.FramePadding.x * 2.0f;
    auto calcBtnWidth = [&](const char* label) {
        return ImGui::CalcTextSize(label).x + btnPadX;
    };

    constexpr float kWeightSideBySidePart1     = 0.43f;
    constexpr float kWeightSideBySidePart2     = 0.57f;
    constexpr float kWeightStackedOnline       = 0.35f;
    constexpr float kWeightStackedActiveMuted  = 0.25f;
    constexpr float kWeightStackedAllBlacklist = 0.40f;
    constexpr float kPrefPart1ExtraPerCol      = 2.0f;

    const float footerBtnH    = ImGui::GetFrameHeight();
    const float bottomReserve = footerBtnH + style.ItemSpacing.y * 2.0f;
    const float availW        = layout.availWidth();

    auto drawHeaderWithRightControl = [&](const std::string& titleText,
                                          float rightWidth,
                                          const ImVec4& col,
                                          float maxWidth) {
        const float maxTextW = (std::max)(80.0f, maxWidth - rightWidth - style.ItemSpacing.x);
        ImGui::AlignTextToFramePadding();
        fitUtf8TextToWidthInto(titleText, maxTextW, fittedNameScratch_);
        ImGui::TextColored(col, "%s", fittedNameScratch_.c_str());
        if (!layout.measuring() && fittedNameScratch_ != titleText && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", titleText.c_str());
        }
    };

    if (!layout.measuring() && !view.nearbyListEnabled) {
        nearbyOnlyFilter_ = false;
    }

    const bool connectedView = layout.measuring() ? true : view.connected;
    // "All" and "Recent" are always offered; "Nearby" only when the server enables the nearby list.
    const bool showNearbyBtn = layout.measuring() ? true : view.nearbyListEnabled;

    // -------------------------------------------------------------------------
    // Precompute exact content-driven minimums for Part 1 & Part 2
    // -------------------------------------------------------------------------
    constexpr float kMinPlayerNameW  = 120.0f;
    constexpr float kStatusIconPx    = 16.0f;
    constexpr float kPrefPlayerNameW = kMinPlayerNameW;

    const char* muteHereTxt   = loc.tr(TextKey::BlacklistMuteHereBtn);
    const char* muteAllTxt    = loc.tr(TextKey::BlacklistMuteAllBtn);
    const char* unmuteTxt     = loc.tr(TextKey::BlacklistUnmuteButton);
    const char* unmuteHereTxt = loc.tr(TextKey::BlacklistUnmuteHereButton);
    const float pairBtnW      = calcBtnWidth(muteHereTxt) + calcBtnWidth(muteAllTxt) + style.ItemInnerSpacing.x;
    const float maxActionBtnW = (std::max)({pairBtnW, calcBtnWidth(unmuteTxt), calcBtnWidth(unmuteHereTxt)});
    const float vol200W       = calcBtnWidth("200%");
    const float maxBadgeTextW = (std::max)(
        ImGui::CalcTextSize(loc.tr(TextKey::VoiceStatusNoMicBadge)).x,
        ImGui::CalcTextSize(loc.tr(TextKey::VoiceStatusNoHearBadge)).x);
    const float maxBadgeW     = kStatusIconPx + 4.0f + maxBadgeTextW + style.ItemSpacing.x;
    const float childChromeW  = style.WindowPadding.x * 2.0f + style.ScrollbarSize + 4.0f;

    const char* titleOnlineTxt  = loc.tr(TextKey::BlacklistPlayersOnline);
    const char* allFilterTxt    = loc.tr(TextKey::BlacklistFilterAll);
    const char* nearbyFilterTxt = loc.tr(TextKey::BlacklistFilterNearby);
    const char* recentFilterTxt = loc.tr(TextKey::BlacklistFilterRecent);
    const float filterBtnsW     = calcBtnWidth(allFilterTxt) + style.ItemInnerSpacing.x + calcBtnWidth(recentFilterTxt) +
        (showNearbyBtn ? (style.ItemInnerSpacing.x + calcBtnWidth(nearbyFilterTxt)) : 0.0f);
    const float leftHeaderMinW = ImGui::CalcTextSize(titleOnlineTxt).x +
        style.ItemSpacing.x + filterBtnsW + childChromeW;
    const float leftRowMinW = kMinPlayerNameW + maxBadgeW + style.ItemSpacing.x +
        vol200W + style.ItemInnerSpacing.x + maxActionBtnW + childChromeW;
    const float leftMinW  = (std::max)(leftHeaderMinW, leftRowMinW);
    const float leftPrefW = (std::max)(leftHeaderMinW, leftRowMinW - kMinPlayerNameW + kPrefPlayerNameW) +
        kPrefPart1ExtraPerCol;

    const char* rmTxt  = loc.tr(TextKey::BlacklistRemoveBtn);
    const char* clrTxt = loc.tr(TextKey::BlacklistClearAll);
    const float rmW    = calcBtnWidth(rmTxt);
    const float clrW   = calcBtnWidth(clrTxt);
    const char* scopeAllTxt = loc.tr(TextKey::BlacklistScopeAllLabel);
    const char* scopeSrvTxt = loc.tr(TextKey::BlacklistScopeServerLabel);
    char scopeTagSample[64]{};
    const char* widestScope =
        (ImGui::CalcTextSize(scopeAllTxt).x >= ImGui::CalcTextSize(scopeSrvTxt).x) ? scopeAllTxt : scopeSrvTxt;
    std::snprintf(scopeTagSample, sizeof(scopeTagSample), "[%s]", widestScope);
    const float scopeTagW = ImGui::CalcTextSize(scopeTagSample).x;

    char rightHdrSample[96]{};
    std::snprintf(rightHdrSample, sizeof(rightHdrSample), "%s (999)", loc.tr(TextKey::BlacklistMutedList));
    const float rightHeaderMinW = ImGui::CalcTextSize(rightHdrSample).x + style.ItemSpacing.x + clrW + childChromeW;
    const float rightRowMinW    = kMinPlayerNameW + style.ItemSpacing.x + scopeTagW + style.ItemSpacing.x + rmW + childChromeW;
    const float rightMinW       = (std::max)(rightHeaderMinW, rightRowMinW);
    const float rightPrefW      = (std::max)(rightHeaderMinW, rightRowMinW - kMinPlayerNameW + kPrefPlayerNameW) +
        kPrefPart1ExtraPerCol;

    const char* originBtnTxt = loc.tr(TextKey::BlacklistScopeOriginBtn);
    const float actionsColW  = (std::max)(
        calcBtnWidth(originBtnTxt) + calcBtnWidth(muteAllTxt) + calcBtnWidth(rmTxt) +
            style.ItemInnerSpacing.x * 2.0f + style.CellPadding.x * 2.0f + 4.0f,
        ImGui::CalcTextSize(loc.tr(TextKey::BlacklistColActions)).x + style.CellPadding.x * 2.0f + 4.0f);
    const float scopeColW    = (std::max)({
        128.0f,
        ImGui::CalcTextSize(loc.tr(TextKey::BlacklistColScope)).x + style.CellPadding.x * 2.0f + 6.0f,
        (std::max)(ImGui::CalcTextSize(scopeAllTxt).x, ImGui::CalcTextSize(scopeSrvTxt).x) + style.CellPadding.x * 2.0f + 6.0f});
    const float epColW       = (std::max)(
        134.0f,
        ImGui::CalcTextSize(loc.tr(TextKey::BlacklistColEndpoint)).x + style.CellPadding.x * 2.0f + 6.0f);
    const float part2MinW    =
        110.0f + 130.0f + epColW + scopeColW + actionsColW +
        style.CellPadding.x * 8.0f + style.ScrollbarSize + 12.0f;
    const float part2PrefW   = part2MinW;

    const float textLineH       = ImGui::GetTextLineHeightWithSpacing();
    const float listHdrExtraPx  = ImGui::GetFrameHeight() + style.ItemSpacing.y * 2.0f + style.WindowPadding.y * 2.0f + 4.0f;
    const float part2HdrExtraPx = ImGui::GetFrameHeight() + style.ItemSpacing.y + style.CellPadding.y * 2.0f + 6.0f;
    const float minPart1RowH    = std::ceil(kListMinRowsPart1 * textLineH + listHdrExtraPx);
    const float prefPart1RowH   = std::ceil(kListPrefRowsPart1 * textLineH + listHdrExtraPx);
    const float minPart2H       = std::ceil(kListMinRowsAllBlacklist * textLineH + part2HdrExtraPx);
    const float prefPart2H      = std::ceil(kListPrefRowsAllBlacklist * textLineH + part2HdrExtraPx);

    float part2H = minPart2H;

    // =========================================================================
    // Part 1: Current server
    // =========================================================================
    if (!connectedView) {
        ImGui::TextColored(ImVec4(0.86f, 0.90f, 0.96f, 1.0f), "%s", loc.tr(TextKey::BlacklistCurrentServerHeader));
        const float boxW = layout.fillWidth((std::max)(leftMinW, part2MinW), leftPrefW + style.ItemSpacing.x + rightPrefW);
        const float boxH = ImGui::GetTextLineHeightWithSpacing() + style.WindowPadding.y * 2.0f + 4.0f;
        if (layout.beginListChild("##Part1Disconnected", boxW, boxH, true, ImGuiWindowFlags_NoScrollbar)) {
            ImGui::TextDisabled("%s", loc.tr(TextKey::BlacklistDisconnected));
        }
        layout.endListChild();
    } else {
        std::string srvTitle = loc.tr(TextKey::BlacklistCurrentServerHeader);
        if (!view.serverName.empty() && !view.serverEndpoint.empty()) {
            srvTitle += ": " + view.serverName + " (" + view.serverEndpoint + ")";
        } else if (!view.serverEndpoint.empty()) {
            srvTitle += ": " + view.serverEndpoint;
        }

        const float minSearchHdrW = ImGui::CalcTextSize(loc.tr(TextKey::BlacklistCurrentServerHeader)).x + 120.0f + style.ItemSpacing.x;
        const float searchW = layout.flexWidth(140.0f, 260.0f, ImGui::CalcTextSize(loc.tr(TextKey::BlacklistCurrentServerHeader)).x + style.ItemSpacing.x + 20.0f);
        const float part1WidthBound = (layout.measuring() && layout.passWidth() <= 0.0f)
            ? (layout.mode() == MeasureMode::MeasureMin
                   ? (std::max)({minSearchHdrW, leftMinW, rightMinW})
                   : (std::max)(minSearchHdrW, leftPrefW + style.ItemSpacing.x + rightPrefW))
            : availW;

        drawHeaderWithRightControl(srvTitle, searchW, ImVec4(0.86f, 0.90f, 0.96f, 1.0f), part1WidthBound);
        placeRightOnSameLine(part1WidthBound, searchW);
        ImGui::SetNextItemWidth(searchW);
        ImGui::InputTextWithHint("##BlacklistSearch", loc.tr(TextKey::BlacklistSearchPlaceholder),
                                 searchBuf_, sizeof(searchBuf_));

        const float stackThresholdW = std::ceil(leftMinW + rightMinW + style.ItemSpacing.x);
        const bool stackPart1 = (layout.measuring() && layout.passWidth() <= 0.0f)
            ? (layout.mode() == MeasureMode::MeasureMin)
            : (availW + 0.5f < stackThresholdW);

        float leftW  = 0.0f;
        float rightW = 0.0f;
        if (layout.measuring() && layout.passWidth() <= 0.0f) {
            if (stackPart1) {
                leftW  = (std::max)(leftMinW, rightMinW);
                rightW = leftW;
            } else {
                leftW  = leftPrefW;
                rightW = rightPrefW;
            }
        } else if (stackPart1) {
            leftW  = (std::max)(leftMinW, availW);
            rightW = (std::max)(rightMinW, availW);
        } else {
            const float usableW = availW - style.ItemSpacing.x;
            leftW  = std::clamp(usableW * 0.60f, leftMinW, (std::max)(leftMinW, usableW - rightMinW));
            rightW = (std::max)(rightMinW, usableW - leftW);
        }

        const float part2HeaderH = ImGui::GetFrameHeight();
        const float sideBySideNonListH = style.ItemSpacing.y * 3.0f + part2HeaderH + bottomReserve;
        const float stackedNonListH    = style.ItemSpacing.y * 4.0f + part2HeaderH + bottomReserve;

        float leftH  = minPart1RowH;
        float rightH = minPart1RowH;
        if (stackPart1) {
            const std::array<float, 3> mins{minPart1RowH, minPart1RowH, minPart2H};
            const std::array<float, 3> weights{
                kWeightStackedOnline, kWeightStackedActiveMuted, kWeightStackedAllBlacklist};
            std::array<float, 3> heights{};
            const float budget = layout.measuring()
                ? 0.0f
                : (std::max)(0.0f, layout.availHeight() - stackedNonListH);
            layout.distributeHeights(mins, weights, budget, heights);
            leftH  = heights[0];
            rightH = heights[1];
            part2H = heights[2];
        } else {
            const std::array<float, 2> mins{minPart1RowH, minPart2H};
            const std::array<float, 2> weights{kWeightSideBySidePart1, kWeightSideBySidePart2};
            std::array<float, 2> heights{};
            float budget = 0.0f;
            if (layout.measuring()) {
                if (layout.mode() == MeasureMode::MeasurePreferred) {
                    const float prefSurplus = (std::max)(
                        (prefPart1RowH - minPart1RowH) / kWeightSideBySidePart1,
                        (prefPart2H - minPart2H) / kWeightSideBySidePart2);
                    budget = minPart1RowH + minPart2H + prefSurplus;
                }
            } else {
                budget = (std::max)(0.0f, layout.availHeight() - sideBySideNonListH);
            }
            layout.distributeHeights(mins, weights, budget, heights);
            leftH  = heights[0];
            rightH = heights[0];
            part2H = heights[1];
        }
        const std::string_view filter(searchBuf_);

        // Left child: Online / Nearby players on current server
        if (layout.beginListChild("##OnlinePlayers", leftW, leftH, true)) {
            const float hdrStartX = ImGui::GetCursorPosX();
            const float hdrMaxX   = hdrStartX + leftW - style.WindowPadding.x * 2.0f -
                                    (layout.measuring() ? style.ScrollbarSize : 0.0f);

            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(titleOnlineTxt);
            {
                const float titleEndX = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
                if (titleEndX + style.ItemSpacing.x + filterBtnsW <= hdrMaxX) {
                    ImGui::SameLine((std::max)(titleEndX + style.ItemSpacing.x, hdrMaxX - filterBtnsW));
                } else {
                    ImGui::SameLine(0.0f, style.ItemSpacing.x);
                }

                auto drawFilterBtn = [&](const char* lbl, bool active, bool targetNearby, bool targetRecent) {
                    if (active) {
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.44f, 0.72f, 0.95f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.52f, 0.82f, 1.0f));
                    }
                    if (ImGui::SmallButton(lbl) && !layout.measuring()) {
                        nearbyOnlyFilter_ = targetNearby;
                        recentFilter_     = targetRecent;
                    }
                    if (active) {
                        ImGui::PopStyleColor(2);
                    }
                };
                drawFilterBtn(allFilterTxt, !nearbyOnlyFilter_ && !recentFilter_, false, false);
                if (showNearbyBtn) {
                    ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
                    drawFilterBtn(nearbyFilterTxt, nearbyOnlyFilter_ && !recentFilter_, true, false);
                }
                ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
                drawFilterBtn(recentFilterTxt, recentFilter_, false, true);
                if (!layout.measuring() && ImGui::IsItemHovered()) {
                    setWrappedTooltip(loc.tr(TextKey::RecentFilterTip));
                }
            }
            ImGui::Separator();

            if (!layout.measuring()) {
                listedPlayersScratch_.clear();
                listedRecentScratch_.clear();
                if (recentFilter_) {
                    for (const auto& r : view.recentSpeakers) {
                        if (!filter.empty() && !containsIgnoreCase(r.player.name, filter)) {
                            continue;
                        }
                        listedPlayersScratch_.push_back(&r.player);
                        listedRecentScratch_.push_back(&r);
                    }
                } else if (view.nearbyListEnabled && nearbyOnlyFilter_ && precomputedNearbyOrder != nullptr) {
                    for (const std::size_t idx : *precomputedNearbyOrder) {
                        if (idx >= view.onlinePlayers.size()) {
                            continue;
                        }
                        const auto& p = view.onlinePlayers[idx];
                        if (p.name.empty() || !p.streamedIn) {
                            continue;
                        }
                        if (!filter.empty()) {
                            char rowLabel[96];
                            std::snprintf(rowLabel, sizeof(rowLabel), "%s [%u]", p.name.c_str(), static_cast<unsigned>(p.id));
                            if (!containsIgnoreCase(rowLabel, filter)) {
                                continue;
                            }
                        }
                        listedPlayersScratch_.push_back(&p);
                    }
                } else {
                    for (const auto& p : view.onlinePlayers) {
                        if (p.name.empty()) {
                            continue;
                        }
                        if (view.nearbyListEnabled && nearbyOnlyFilter_ && !p.streamedIn) {
                            continue;
                        }
                        if (!filter.empty()) {
                            char rowLabel[96];
                            std::snprintf(rowLabel, sizeof(rowLabel), "%s [%u]", p.name.c_str(), static_cast<unsigned>(p.id));
                            if (!containsIgnoreCase(rowLabel, filter)) {
                                continue;
                            }
                        }
                        listedPlayersScratch_.push_back(&p);
                    }
                    if (view.nearbyListEnabled && nearbyOnlyFilter_) {
                        std::stable_sort(listedPlayersScratch_.begin(), listedPlayersScratch_.end(),
                                         [](const BlacklistOnlinePlayerView* a, const BlacklistOnlinePlayerView* b) {
                                             if (a->distanceMeters != b->distanceMeters) {
                                                 return a->distanceMeters < b->distanceMeters;
                                             }
                                             return a->id < b->id;
                                         });
                    }
                }

                if (listedPlayersScratch_.empty() && recentFilter_) {
                    ImGui::TextDisabled("%s", loc.tr(TextKey::RecentEmpty));
                } else if (listedPlayersScratch_.empty() && view.nearbyListEnabled && nearbyOnlyFilter_) {
                    ImGui::TextDisabled("%s", loc.tr(TextKey::BlacklistNearbyEmpty));
                }

                for (std::size_t rowIdx = 0; rowIdx < listedPlayersScratch_.size(); ++rowIdx) {
                    const auto& p = *listedPlayersScratch_[rowIdx];
                    const RecentSpeakerRowView* recentRow =
                        (recentFilter_ && rowIdx < listedRecentScratch_.size()) ? listedRecentScratch_[rowIdx] : nullptr;
                    if (!recentFilter_ && nearbyOnlyFilter_ && view.nearbyListEnabled) {
                        // Nearby list: show who is speaking or spoke recently, like the Recent list.
                        for (const auto& r : view.recentSpeakers) {
                            if (r.connected && r.player.id == p.id && r.player.name == p.name) {
                                recentRow = &r;
                                break;
                            }
                        }
                    }
                    char rowLabel[96];
                    if (recentRow && !recentRow->connected) {
                        // The id may already belong to someone else.
                        std::snprintf(rowLabel, sizeof(rowLabel), "%s", p.name.c_str());
                    } else {
                        std::snprintf(rowLabel, sizeof(rowLabel), "%s [%u]", p.name.c_str(), static_cast<unsigned>(p.id));
                    }
                    char recentBuf[96]{};
                    if (recentRow) {
                        char agoBuf[48]{};
                        if (recentRow->speaking) {
                            std::snprintf(agoBuf, sizeof(agoBuf), "%s", loc.tr(TextKey::RecentSpeakingNow));
                        } else if (recentRow->secondsAgo < 60u) {
                            std::snprintf(agoBuf, sizeof(agoBuf), loc.tr(TextKey::RecentSecondsAgoFmt),
                                          static_cast<unsigned>(recentRow->secondsAgo));
                        } else {
                            std::snprintf(agoBuf, sizeof(agoBuf), loc.tr(TextKey::RecentMinutesAgoFmt),
                                          static_cast<unsigned>(recentRow->secondsAgo / 60u));
                        }
                        if (recentRow->connected) {
                            std::snprintf(recentBuf, sizeof(recentBuf), "%s", agoBuf);
                        } else {
                            std::snprintf(recentBuf, sizeof(recentBuf), "%s \xC2\xB7 %s",
                                          loc.tr(TextKey::RecentLeftServer), agoBuf);
                        }
                    }
                    const float recentBlockW = recentRow
                        ? (ImGui::CalcTextSize(recentBuf).x + style.ItemSpacing.x)
                        : 0.0f;

                    const int volPct = cfg.getPlayerVolumePct(p.name, view.serverEndpoint);
                    char volBtnDisplay[16]{};
                    char volBtnBuf[24]{};
                    std::snprintf(volBtnDisplay, sizeof(volBtnDisplay), "%d%%", volPct);
                    std::snprintf(volBtnBuf, sizeof(volBtnBuf), "%d%%##vol", volPct);
                    const float volBtnW = calcBtnWidth(volBtnDisplay);

                    const config::BlacklistEntry* blocking   = cfg.findBlockingEntry(p.name, view.serverEndpoint);
                    const config::BlacklistEntry* originHere = cfg.findOriginEntry(p.name, view.serverEndpoint);

                    float blockBtnsW = pairBtnW;
                    if (blocking) {
                        blockBtnsW = calcBtnWidth(originHere ? unmuteTxt : unmuteHereTxt);
                    }
                    const float btnsW = volBtnW + style.ItemInnerSpacing.x + blockBtnsW;

                    const bool showStatus = view.voiceStatusEnabled &&
                                            p.voiceState != protocol::PlayerVoiceState::Ok;
                    IDirect3DTexture9* statusTex = nullptr;
                    const char* statusBadge = nullptr;
                    const char* statusTooltip = nullptr;
                    ImVec4 statusCol(0.75f, 0.77f, 0.82f, 0.94f);
                    if (showStatus) {
                        if (p.voiceState == protocol::PlayerVoiceState::CannotHear) {
                            statusTex     = view.textures ? view.textures->speakerDeaf : nullptr;
                            statusBadge   = loc.tr(TextKey::VoiceStatusNoHearBadge);
                            statusTooltip = loc.tr(TextKey::VoiceStatusNoHearTooltip);
                            statusCol     = ImVec4(0.88f, 0.42f, 0.37f, 0.95f);
                        } else {
                            statusTex     = view.textures ? view.textures->microMissing : nullptr;
                            statusBadge   = loc.tr(TextKey::VoiceStatusNoMicBadge);
                            statusTooltip = loc.tr(TextKey::VoiceStatusNoMicTooltip);
                            statusCol     = ImVec4(0.75f, 0.77f, 0.82f, 0.94f);
                        }
                    }

                    // Recent rows can repeat an id (a player who left and the one who got the id).
                    ImGui::PushID(recentFilter_ ? static_cast<int>(0x10000u + rowIdx) : static_cast<int>(p.id));
                    const float winX         = ImGui::GetWindowPos().x;
                    const float rowStart     = ImGui::GetCursorPosX();
                    const float availRowW    = leftW - style.WindowPadding.x * 2.0f - style.ScrollbarSize;
                    const float contentAvail = rowStart + availRowW;

                    const float statusBlockW = (showStatus && statusBadge)
                        ? (kStatusIconPx + 4.0f + ImGui::CalcTextSize(statusBadge).x + style.ItemSpacing.x)
                        : 0.0f;
                    const float maxNameW =
                        (std::max)(40.0f, availRowW - btnsW - statusBlockW - recentBlockW - style.ItemSpacing.x);
                    fitUtf8TextToWidthInto(rowLabel, maxNameW, fittedNameScratch_);

                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(fittedNameScratch_.c_str());
                    if (fittedNameScratch_ != rowLabel && ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("%s", rowLabel);
                    }
                    float lineEndX = ImGui::GetItemRectMax().x - winX;
                    if (recentRow) {
                        ImGui::SameLine(0.0f, style.ItemSpacing.x);
                        ImGui::AlignTextToFramePadding();
                        const ImVec4 recentCol = recentRow->speaking
                            ? ImVec4(0.40f, 0.85f, 0.45f, 1.0f)
                            : ImGui::GetStyle().Colors[ImGuiCol_TextDisabled];
                        ImGui::TextColored(recentCol, "%s", recentBuf);
                        lineEndX = ImGui::GetItemRectMax().x - winX;
                    }

                    if (showStatus && statusBadge) {
                        ImGui::SameLine(0.0f, style.ItemSpacing.x);
                        ImGui::BeginGroup();
                        const float lineH    = ImGui::GetFrameHeight();
                        const float yOff     = (std::max)(0.0f, (lineH - kStatusIconPx) * 0.5f);
                        const ImVec2 pCursor = ImGui::GetCursorScreenPos();
                        ImGui::Dummy(ImVec2(kStatusIconPx, lineH));
                        if (statusTex) {
                            ImGui::GetWindowDrawList()->AddImage(
                                reinterpret_cast<ImTextureID>(statusTex),
                                ImVec2(pCursor.x, pCursor.y + yOff),
                                ImVec2(pCursor.x + kStatusIconPx, pCursor.y + yOff + kStatusIconPx));
                        }
                        ImGui::SameLine(0.0f, 4.0f);
                        ImGui::AlignTextToFramePadding();
                        ImGui::TextColored(statusCol, "%s", statusBadge);
                        ImGui::EndGroup();
                        if (statusTooltip && ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("%s", statusTooltip);
                        }
                        lineEndX = ImGui::GetItemRectMax().x - winX;
                    }

                    ImGui::SameLine((std::max)(lineEndX + style.ItemSpacing.x, contentAvail - btnsW));

                    const bool nonDefaultVol = (volPct != config::kDefaultPlayerVolume);
                    if (nonDefaultVol) {
                        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.55f, 0.42f, 0.14f, 0.85f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.68f, 0.52f, 0.18f, 0.95f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.75f, 0.58f, 0.20f, 1.00f));
                        ImGui::PushStyleColor(ImGuiCol_Text,          ImVec4(1.00f, 0.92f, 0.65f, 1.00f));
                    }
                    if (ImGui::SmallButton(volBtnBuf)) {
                        volDragActive_ = false;
                        ImGui::OpenPopup("VolPop");
                    }
                    if (nonDefaultVol) {
                        ImGui::PopStyleColor(4);
                    }
                    if (ImGui::BeginPopup("VolPop", ImGuiWindowFlags_AlwaysAutoResize)) {
                        ImGui::TextUnformatted(loc.tr(TextKey::PlayerVolumePopupTitle));
                        ImGui::TextDisabled("%s [%u]", p.name.c_str(), static_cast<unsigned>(p.id));
                        const int beforePct = volPct;
                        int editVol = volPct;
                        SliderArrowResult volRes{};
                        const bool volMoved = sliderIntWithArrows(
                            "##PlayerVol", editVol, 0, config::kMaxPlayerVolume, 1, "%d%%", 200.0f, nullptr, &volRes);
                        if (volRes.sliderActivated) {
                            volDragActive_ = true;
                            volDragInitialPct_ = beforePct;
                        }
                        if (volMoved && volRes.changedByArrow) {
                            volDragActive_ = false;
                            if (cfg.setPlayerVolumePct(p.name, view.serverName, view.serverEndpoint, editVol, false, true)) {
                                dirty = true;
                            }
                            if (editVol != beforePct) {
                                SVPLUS_LOG_INF_CAT(
                                    "config",
                                    "Changed player_volume for '%s' (%s): %d%% -> %d%%",
                                    p.name.c_str(),
                                    view.serverEndpoint.c_str(),
                                    beforePct,
                                    editVol);
                            }
                        } else if (volMoved && volRes.changedBySlider) {
                            (void)cfg.setPlayerVolumePct(
                                p.name, view.serverName, view.serverEndpoint, editVol, false, false);
                        }
                        if (volRes.sliderDeactivatedAfterEdit) {
                            const int startPct = volDragActive_ ? volDragInitialPct_ : beforePct;
                            volDragActive_ = false;
                            if (cfg.setPlayerVolumePct(
                                    p.name, view.serverName, view.serverEndpoint, editVol, false, true) ||
                                editVol != startPct) {
                                dirty = true;
                            }
                            if (editVol != startPct) {
                                SVPLUS_LOG_INF_CAT(
                                    "config",
                                    "Changed player_volume for '%s' (%s): %d%% -> %d%%",
                                    p.name.c_str(),
                                    view.serverEndpoint.c_str(),
                                    startPct,
                                    editVol);
                            }
                        }
                        ImGui::SameLine();
                        if (ImGui::Button((std::string(loc.tr(TextKey::ResetButton)) + "##ResetPlayerVol").c_str())) {
                            const int beforeReset = cfg.getPlayerVolumePct(p.name, view.serverEndpoint);
                            volDragActive_ = false;
                            if (cfg.setPlayerVolumePct(p.name, view.serverName, view.serverEndpoint,
                                                       config::kDefaultPlayerVolume, false, true)) {
                                dirty = true;
                            }
                            if (beforeReset != config::kDefaultPlayerVolume) {
                                SVPLUS_LOG_INF_CAT(
                                    "config",
                                    "Changed player_volume for '%s' (%s): %d%% -> %d%%",
                                    p.name.c_str(),
                                    view.serverEndpoint.c_str(),
                                    beforeReset,
                                    config::kDefaultPlayerVolume);
                            }
                        }
                        ImGui::SameLine();
                        if (ImGui::Button((std::string(loc.tr(TextKey::PopupOk)) + "##ClosePlayerVol").c_str())) {
                            volDragActive_ = false;
                            ImGui::CloseCurrentPopup();
                        }
                        if (!ImGui::GetIO().WantTextInput &&
                            (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                             ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))) {
                            volDragActive_ = false;
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::EndPopup();
                    }

                    ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
                    if (!blocking) {
                        if (ImGui::SmallButton(muteHereTxt)) {
                            if (cfg.mutePlayer(p.name, view.serverName, view.serverEndpoint, config::BlacklistScope::Server)) {
                                dirty = true;
                            }
                        }
                        ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
                        if (ImGui::SmallButton(muteAllTxt)) {
                            if (cfg.mutePlayer(p.name, view.serverName, view.serverEndpoint, config::BlacklistScope::All)) {
                                dirty = true;
                            }
                        }
                    } else if (originHere) {
                        if (ImGui::SmallButton(unmuteTxt)) {
                            if (cfg.removeBlacklistEntry(p.name, view.serverEndpoint)) {
                                dirty = true;
                            }
                        }
                    } else {
                        if (ImGui::SmallButton(unmuteHereTxt)) {
                            if (cfg.setBlacklistEntryScope(blocking->playerName, blocking->serverEndpoint,
                                                           config::BlacklistScope::Server)) {
                                dirty = true;
                            }
                        }
                        const std::string originLabel =
                            !blocking->serverName.empty() ? blocking->serverName : blocking->serverEndpoint;
                        char originNote[256]{};
                        std::snprintf(originNote, sizeof(originNote), loc.tr(TextKey::BlacklistMutedAllFromFmt),
                                      originLabel.c_str());
                        ImGui::Indent(12.0f);
                        fitUtf8TextToWidthInto(originNote, (std::max)(60.0f, availRowW - 14.0f), fittedCellScratch_);
                        ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f), "%s", fittedCellScratch_.c_str());
                        if (fittedCellScratch_ != originNote && ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("%s", originNote);
                        }
                        ImGui::Unindent(12.0f);
                    }
                    ImGui::PopID();
                }
            }
        }
        layout.endListChild();

        if (!stackPart1) {
            ImGui::SameLine();
        }

        // Right child: Blocked entries active on current server
        activeEntriesScratch_.clear();
        std::size_t clearableCount = 0;
        if (!layout.measuring()) {
            for (const auto& e : cfg.blacklistEntries) {
                const bool isLocal = equalsIgnoreCase(e.serverEndpoint, view.serverEndpoint);
                if (isLocal || e.scope == config::BlacklistScope::All) {
                    activeEntriesScratch_.push_back(&e);
                    if (isLocal) {
                        ++clearableCount;
                    }
                }
            }
        }

        if (layout.beginListChild("##ActiveMuted", rightW, rightH, true)) {
            const float hdrMaxX = ImGui::GetCursorPosX() + rightW - style.WindowPadding.x * 2.0f -
                                  (layout.measuring() ? style.ScrollbarSize : 0.0f);
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%s (%zu)", loc.tr(TextKey::BlacklistMutedList), activeEntriesScratch_.size());
            if (layout.visible(clearableCount > 0)) {
                const float endX = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
                if (endX + style.ItemSpacing.x + clrW <= hdrMaxX) {
                    ImGui::SameLine((std::max)(endX + style.ItemSpacing.x, hdrMaxX - clrW));
                } else {
                    ImGui::SameLine(0.0f, style.ItemSpacing.x);
                }
                if (ImGui::SmallButton(clrTxt) && !layout.measuring()) {
                    if (cfg.clearOriginServerBlacklist(view.serverEndpoint) > 0) {
                        dirty = true;
                    }
                }
            }
            ImGui::Separator();

            if (!layout.measuring()) {
                if (activeEntriesScratch_.empty()) {
                    ImGui::TextDisabled("%s", loc.tr(TextKey::BlacklistEmpty));
                } else {
                    for (std::size_t idx = 0; idx < activeEntriesScratch_.size(); ++idx) {
                        const auto* e = activeEntriesScratch_[idx];
                        if (!containsIgnoreCase(e->playerName, filter) &&
                            !containsIgnoreCase(e->serverName, filter) &&
                            !containsIgnoreCase(e->serverEndpoint, filter)) {
                            continue;
                        }
                        const bool isAll = (e->scope == config::BlacklistScope::All);
                        const char* scopeTag = isAll ? scopeAllTxt : scopeSrvTxt;
                        char scopeBuf[64]{};
                        std::snprintf(scopeBuf, sizeof(scopeBuf), "[%s]", scopeTag);
                        const float scopeW = ImGui::CalcTextSize(scopeBuf).x;

                        ImGui::PushID(static_cast<int>(2000 + idx));
                        const float rowStart   = ImGui::GetCursorPosX();
                        const float availRowW  = rightW - style.WindowPadding.x * 2.0f - style.ScrollbarSize;
                        const float nameMaxW   = (std::max)(40.0f, availRowW - scopeW - rmW - style.ItemSpacing.x * 2.0f);
                        fitUtf8TextToWidthInto(e->playerName, nameMaxW, fittedNameScratch_);

                        ImGui::AlignTextToFramePadding();
                        ImGui::TextUnformatted(fittedNameScratch_.c_str());
                        if (fittedNameScratch_ != e->playerName && ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("%s", e->playerName.c_str());
                        }
                        ImGui::SameLine();
                        ImGui::TextDisabled("%s", scopeBuf);
                        ImGui::SameLine(rowStart + (std::max)(0.0f, availRowW - rmW));
                        if (ImGui::SmallButton(rmTxt)) {
                            const std::string pCopy  = e->playerName;
                            const std::string epCopy = e->serverEndpoint;
                            if (cfg.removeBlacklistEntry(pCopy, epCopy)) {
                                dirty = true;
                            }
                        }
                        ImGui::PopID();
                    }
                }
            }
        }
        layout.endListChild();
    }

    // =========================================================================
    // Part 2: Full blacklist across all servers (always visible)
    // =========================================================================
    ImGui::Spacing();
    char allTitleBuf[128]{};
    std::snprintf(allTitleBuf, sizeof(allTitleBuf), "%s (%zu)",
                  loc.tr(TextKey::BlacklistAllHeader), cfg.blacklistEntries.size());
    const float allHeaderMinW = ImGui::CalcTextSize(loc.tr(TextKey::BlacklistAllHeader)).x + 48.0f;
    const float allSearchW    = layout.flexWidth(140.0f, 300.0f, allHeaderMinW + style.ItemSpacing.x);
    const float part2Width    = (layout.measuring() && layout.passWidth() <= 0.0f)
        ? (layout.mode() == MeasureMode::MeasureMin ? part2MinW : part2PrefW)
        : (std::max)(part2MinW, availW);

    drawHeaderWithRightControl(allTitleBuf, allSearchW, ImVec4(0.86f, 0.90f, 0.96f, 1.0f), part2Width);
    placeRightOnSameLine(part2Width, allSearchW);
    ImGui::SetNextItemWidth(allSearchW);
    ImGui::InputTextWithHint("##BlacklistAllSearch", loc.tr(TextKey::BlacklistAllSearchPlaceholder),
                             allSearchBuf_, sizeof(allSearchBuf_));

    if (!connectedView) {
        const std::array<float, 1> mins{minPart2H};
        const std::array<float, 1> weights{1.0f};
        std::array<float, 1> heights{};
        const float budget = layout.measuring()
            ? ((layout.mode() == MeasureMode::MeasurePreferred) ? prefPart2H : 0.0f)
            : (std::max)(0.0f, layout.availHeight() - bottomReserve);
        layout.distributeHeights(mins, weights, budget, heights);
        part2H = heights[0];
    }
    const std::string_view allFilter(allSearchBuf_);

    if (!layout.measuring() && cfg.blacklistEntries.empty()) {
        if (layout.beginListChild("##AllBlacklistEmpty", part2Width, part2H, true, ImGuiWindowFlags_NoScrollbar)) {
            ImGui::TextDisabled("%s", loc.tr(TextKey::BlacklistEmpty));
        }
        layout.endListChild();
        return;
    }

    if (!layout.measuring()) {
        sortedBlacklistIndicesScratch_.clear();
        for (std::size_t i = 0; i < cfg.blacklistEntries.size(); ++i) {
            const auto& e = cfg.blacklistEntries[i];
            if (!containsIgnoreCase(e.playerName, allFilter) &&
                !containsIgnoreCase(e.serverName, allFilter) &&
                !containsIgnoreCase(e.serverEndpoint, allFilter)) {
                continue;
            }
            sortedBlacklistIndicesScratch_.push_back(i);
        }
        std::sort(sortedBlacklistIndicesScratch_.begin(), sortedBlacklistIndicesScratch_.end(), [&](std::size_t ia, std::size_t ib) {
            const auto& a = cfg.blacklistEntries[ia];
            const auto& b = cfg.blacklistEntries[ib];
            const bool aCur = view.connected && !view.serverEndpoint.empty() &&
                              equalsIgnoreCase(a.serverEndpoint, view.serverEndpoint);
            const bool bCur = view.connected && !view.serverEndpoint.empty() &&
                              equalsIgnoreCase(b.serverEndpoint, view.serverEndpoint);
            if (aCur != bCur) {
                return aCur;
            }
            const int srvCmp = compareIgnoreCase(a.serverName, b.serverName);
            if (srvCmp != 0) {
                return srvCmp < 0;
            }
            const int plrCmp = compareIgnoreCase(a.playerName, b.playerName);
            if (plrCmp != 0) {
                return plrCmp < 0;
            }
            return compareIgnoreCase(a.serverEndpoint, b.serverEndpoint) < 0;
        });
    }

    constexpr ImGuiTableFlags kTableFlags =
        ImGuiTableFlags_Borders |
        ImGuiTableFlags_RowBg |
        ImGuiTableFlags_ScrollY |
        ImGuiTableFlags_Resizable |
        ImGuiTableFlags_SizingFixedFit;

    if (layout.beginTableSafe("##AllBlacklistTable", 5, kTableFlags, part2Width, part2H)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(loc.tr(TextKey::BlacklistColPlayer),   ImGuiTableColumnFlags_WidthStretch, 0.20f);
        ImGui::TableSetupColumn(loc.tr(TextKey::BlacklistColServer),   ImGuiTableColumnFlags_WidthStretch, 0.30f);
        ImGui::TableSetupColumn(loc.tr(TextKey::BlacklistColEndpoint), ImGuiTableColumnFlags_WidthFixed, epColW);
        ImGui::TableSetupColumn(loc.tr(TextKey::BlacklistColScope),    ImGuiTableColumnFlags_WidthFixed, scopeColW);
        ImGui::TableSetupColumn(loc.tr(TextKey::BlacklistColActions),  ImGuiTableColumnFlags_WidthFixed, actionsColW);
        ImGui::TableHeadersRow();

        if (!layout.measuring()) {
            enum class RowAction { None, SetOrigin, SetAll, Remove };
            RowAction pendingAction = RowAction::None;
            std::string actionPlayer;
            std::string actionEp;

            const float stretchAvail = (std::max)(160.0f, part2Width - epColW - scopeColW - actionsColW - style.ScrollbarSize - 24.0f);
            const float playerColEst = (std::max)(60.0f, stretchAvail * 0.40f - style.CellPadding.x * 2.0f);
            const float serverColEst = (std::max)(60.0f, stretchAvail * 0.60f - style.CellPadding.x * 2.0f);

            for (std::size_t rowIdx : sortedBlacklistIndicesScratch_) {
                const auto& e = cfg.blacklistEntries[rowIdx];
                const bool isAll = (e.scope == config::BlacklistScope::All);
                const char* scopeLabel = isAll ? scopeAllTxt : scopeSrvTxt;

                ImGui::TableNextRow();
                ImGui::PushID(static_cast<int>(5000 + rowIdx));

                ImGui::TableSetColumnIndex(0);
                ImGui::AlignTextToFramePadding();
                fitUtf8TextToWidthInto(e.playerName, playerColEst, fittedCellScratch_);
                ImGui::TextUnformatted(fittedCellScratch_.c_str());
                if (fittedCellScratch_ != e.playerName && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", e.playerName.c_str());
                }

                ImGui::TableSetColumnIndex(1);
                const std::string& rawSrv = e.serverName;
                const char* srvFull = rawSrv.empty() ? "-" : rawSrv.c_str();
                fitUtf8TextToWidthInto(srvFull, serverColEst, fittedCellScratch_);
                ImGui::TextUnformatted(fittedCellScratch_.c_str());
                if (!rawSrv.empty() && fittedCellScratch_ != rawSrv && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", rawSrv.c_str());
                }

                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(e.serverEndpoint.c_str());

                ImGui::TableSetColumnIndex(3);
                ImGui::TextUnformatted(scopeLabel);

                ImGui::TableSetColumnIndex(4);
                ImGui::BeginDisabled(!isAll);
                if (ImGui::SmallButton(originBtnTxt)) {
                    pendingAction = RowAction::SetOrigin;
                    actionPlayer  = e.playerName;
                    actionEp      = e.serverEndpoint;
                }
                ImGui::EndDisabled();

                ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
                ImGui::BeginDisabled(isAll);
                if (ImGui::SmallButton(muteAllTxt)) {
                    pendingAction = RowAction::SetAll;
                    actionPlayer  = e.playerName;
                    actionEp      = e.serverEndpoint;
                }
                ImGui::EndDisabled();

                ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
                if (ImGui::SmallButton(rmTxt)) {
                    pendingAction = RowAction::Remove;
                    actionPlayer  = e.playerName;
                    actionEp      = e.serverEndpoint;
                }

                ImGui::PopID();
            }

            if (pendingAction == RowAction::SetOrigin) {
                if (cfg.setBlacklistEntryScope(actionPlayer, actionEp, config::BlacklistScope::Server)) {
                    dirty = true;
                }
            } else if (pendingAction == RowAction::SetAll) {
                if (cfg.setBlacklistEntryScope(actionPlayer, actionEp, config::BlacklistScope::All)) {
                    dirty = true;
                }
            } else if (pendingAction == RowAction::Remove) {
                if (cfg.removeBlacklistEntry(actionPlayer, actionEp)) {
                    dirty = true;
                }
            }
        }

        layout.endTableSafe();
    }
}

void ConfigMenu::renderBlacklistTab(config::ClientConfig& cfg,
                                    Localization& loc,
                                    const UiTextures& textures,
                                    MenuLayout& layout,
                                    bool& dirty) {
    if (layout.measuring()) {
        BlacklistTabView measureView{};
        measureView.connected          = true;
        measureView.voiceStatusEnabled = true;
        measureView.nearbyListEnabled  = true;
        measureView.textures           = &textures;
        renderBlacklistTabImpl(cfg, loc, measureView, nullptr, layout, dirty);
        return;
    }

    const auto& samp  = samp::SampBridge::instance();
    const auto& voice = net::VoiceClient::instance();

    const bool connected          = samp.isConnected();
    const bool voiceStatusEnabled = voice.isServerPlus() && voice.isVoiceStatusEnabled();
    const bool nearbyListEnabled  = voice.isServerPlus() && voice.isNearbyListEnabled();
    const std::size_t connectedCount = connected ? samp.getConnectedRemotePlayerCount() : 0u;
    const auto now = std::chrono::steady_clock::now();

    const bool needRebuild =
        !hasBlacklistCache_ ||
        connected != cachedBlacklistView_.connected ||
        voiceStatusEnabled != cachedBlacklistView_.voiceStatusEnabled ||
        nearbyListEnabled != cachedBlacklistView_.nearbyListEnabled ||
        connectedCount != lastConnectedRemoteCount_ ||
        (now - lastBlacklistRebuild_) >= std::chrono::milliseconds(250);

    if (needRebuild) {
        hasBlacklistCache_        = true;
        lastBlacklistRebuild_     = now;
        lastConnectedRemoteCount_ = connectedCount;

        cachedBlacklistView_.connected          = connected;
        cachedBlacklistView_.voiceStatusEnabled = voiceStatusEnabled;
        cachedBlacklistView_.nearbyListEnabled  = nearbyListEnabled;

        if (!connected) {
            cachedBlacklistView_.serverEndpoint.clear();
            cachedBlacklistView_.serverName.clear();
            cachedBlacklistView_.onlinePlayers.clear();
            cachedBlacklistView_.recentSpeakers.clear();
            cachedNearbyOrder_.clear();
        } else {
            cachedBlacklistView_.serverEndpoint = samp.getServerEndpointKey();
            cachedBlacklistView_.serverName     = samp.getServerHostname();

            samp.collectConnectedRemotePlayers(remotePlayerScratch_, nearbyListEnabled);
            const std::size_t n = remotePlayerScratch_.size();
            if (cachedBlacklistView_.onlinePlayers.size() < n) {
                cachedBlacklistView_.onlinePlayers.resize(n);
            }
            for (std::size_t i = 0; i < n; ++i) {
                const auto& src = remotePlayerScratch_[i];
                auto& dst = cachedBlacklistView_.onlinePlayers[i];
                dst.id = src.id;
                util::ensureUtf8NameInto(std::string_view(src.rawName.data(), src.rawNameLen), dst.name);
                dst.voiceState     = voice.playerVoiceState(src.id);
                dst.streamedIn     = src.streamedIn;
                dst.distanceMeters = src.distanceMeters;
            }
            if (cachedBlacklistView_.onlinePlayers.size() > n) {
                cachedBlacklistView_.onlinePlayers.resize(n);
            }

            // "Recently talked": names were captured while they spoke (converted like the online list).
            cachedBlacklistView_.recentSpeakers.clear();
            for (const auto& r : audio::PlaybackEngine::instance().recentSpeakersSnapshot()) {
                RecentSpeakerRowView row{};
                row.player.id = r.playerId;
                util::ensureUtf8NameInto(r.playerName, row.player.name);
                row.speaking   = r.speaking;
                row.connected  = r.connected;
                row.secondsAgo = r.speaking
                    ? 0u
                    : static_cast<std::uint32_t>((std::max<std::int64_t>)(
                          0, std::chrono::duration_cast<std::chrono::seconds>(now - r.lastHeard).count()));
                if (r.connected) {
                    for (const auto& online : cachedBlacklistView_.onlinePlayers) {
                        if (online.id == r.playerId) {
                            row.player.voiceState     = online.voiceState;
                            row.player.streamedIn     = online.streamedIn;
                            row.player.distanceMeters = online.distanceMeters;
                            break;
                        }
                    }
                }
                cachedBlacklistView_.recentSpeakers.push_back(std::move(row));
            }

            cachedNearbyOrder_.clear();
            if (nearbyListEnabled) {
                for (std::size_t i = 0; i < n; ++i) {
                    if (cachedBlacklistView_.onlinePlayers[i].streamedIn) {
                        cachedNearbyOrder_.push_back(i);
                    }
                }
                std::stable_sort(cachedNearbyOrder_.begin(), cachedNearbyOrder_.end(),
                                 [&](std::size_t ia, std::size_t ib) {
                                     const auto& a = cachedBlacklistView_.onlinePlayers[ia];
                                     const auto& b = cachedBlacklistView_.onlinePlayers[ib];
                                     if (a.distanceMeters != b.distanceMeters) {
                                         return a.distanceMeters < b.distanceMeters;
                                     }
                                     return a.id < b.id;
                                 });
            }
        }
    }

    cachedBlacklistView_.textures = &textures;
    renderBlacklistTabImpl(cfg, loc, cachedBlacklistView_, &cachedNearbyOrder_, layout, dirty);
}

} // namespace svplus::client::ui
