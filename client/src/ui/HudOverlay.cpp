#include "ui/HudOverlay.hpp"

#include "svplus/client/CaptureEngine.hpp"
#include "svplus/client/PlaybackEngine.hpp"
#include "svplus/client/VoiceClient.hpp"
#include "platform/UpdateChecker.hpp"
#include "samp/SampBridge.hpp"
#include "svplus/common/Logger.hpp"
#include "ui/D3D9Hook.hpp"

#include <imgui.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string_view>

namespace svplus::client::ui {
namespace {

constexpr std::uintptr_t kRsGlobalScreenWidthAddr = 0xC17044u;

int tryReadRsGlobalScreenWidth(int fallbackWidth) noexcept {
    int width = 0;
    __try {
        width = *reinterpret_cast<const int*>(kRsGlobalScreenWidthAddr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        width = 0;
    }
    return (width >= 320 && width <= 16384) ? width : (std::max)(320, fallbackWidth);
}

int parseSaMpFontSizeFromCfg(const std::filesystem::path& cfgPath) {
    std::ifstream in(cfgPath, std::ios::in | std::ios::binary);
    if (!in.is_open()) {
        return 0;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        std::size_t s = 0;
        while (s < line.size() && (line[s] == ' ' || line[s] == '\t')) ++s;
        if (s >= line.size() || line[s] == ';' || line[s] == '#') continue;
        const std::string_view sv(line.data() + s, line.size() - s);
        if (sv.size() >= 8 && _strnicmp(sv.data(), "fontsize", 8) == 0) {
            std::size_t eq = sv.find('=', 8);
            if (eq == std::string_view::npos) continue;
            std::size_t v = eq + 1;
            while (v < sv.size() && (sv[v] == ' ' || sv[v] == '\t')) ++v;
            int parsed = 0;
            if (v < sv.size()) {
                char* endp = nullptr;
                const long raw = std::strtol(sv.data() + v, &endp, 10);
                if (endp != sv.data() + v) {
                    parsed = std::clamp(static_cast<int>(raw), -3, 10);
                }
            }
            return parsed;
        }
    }
    return 0;
}

void enableMipLinearCallback(const ImDrawList*, const ImDrawCmd* cmd) {
    if (auto* device = static_cast<IDirect3DDevice9*>(cmd->UserCallbackData)) {
        device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    }
}

void disableMipFilterCallback(const ImDrawList*, const ImDrawCmd* cmd) {
    if (auto* device = static_cast<IDirect3DDevice9*>(cmd->UserCallbackData)) {
        device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    }
}

void drawIconWithMipFilter(IDirect3DTexture9* tex, const ImVec2& size, IDirect3DDevice9* device) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    if (device && draw) {
        draw->AddCallback(&enableMipLinearCallback, device);
    }
    ImGui::Image(reinterpret_cast<ImTextureID>(tex), size);
    if (device && draw) {
        draw->AddCallback(&disableMipFilterCallback, device);
    }
}

/**
 * @brief Returns true when a local speaker stream tag should be rendered in the HUD.
 *        Global tags (`kind == 0`) are only visible while the local player is attached as a listener.
 */
bool isLocalStreamTagVisible(const net::LocalSpeakerStreamTag& tag,
                             const std::function<bool(std::uint32_t)>& isGlobalStreamJoined) {
    if (tag.name.empty() || tag.color == 0u) {
        return false;
    }
    if (tag.kind == 0) {
        return isGlobalStreamJoined
            ? isGlobalStreamJoined(tag.streamId)
            : audio::PlaybackEngine::instance().hasStream(tag.streamId);
    }
    return true;
}

/**
 * @brief Determines whether the local player's row should appear in the HUD speaker list.
 *        Plus servers require at least one visible stream tag; legacy v11 servers show any transmission.
 */
bool shouldShowLocalSpeakerRow(bool localTalking,
                               bool serverIsPlus,
                               std::span<const net::LocalSpeakerStreamTag> localStreams,
                               const std::function<bool(std::uint32_t)>& isGlobalStreamJoined) {
    if (!localTalking) {
        return false;
    }
    if (!serverIsPlus) {
        return true;
    }
    return std::any_of(localStreams.begin(), localStreams.end(), [&](const auto& tag) {
        return isLocalStreamTagVisible(tag, isGlobalStreamJoined);
    });
}

struct ColoredSegment {
    std::string text;
    ImU32       color;
};

void drawSpeakerListRow(IDirect3DTexture9*              iconTex,
                        IDirect3DDevice9*               device,
                        float                           scale,
                        const std::vector<ColoredSegment>& segments) {
    if (segments.empty()) {
        return;
    }
    ImFont* font = ImGui::GetFont();
    const float fontSize = ImGui::GetFontSize();
    const float glyphScale = (font && font->FontSize > 0.0f) ? (fontSize / font->FontSize) : 1.0f;
    const ImFontGlyph* glyphH = font ? font->FindGlyph('H') : nullptr;
    const float hCenterLocal = glyphH
        ? ((glyphH->Y0 + glyphH->Y1) * 0.5f * glyphScale)
        : (fontSize * 0.5f);

    const float outlinePx = (std::max)(1.0f, 1.0f * scale);
    const float iconSize  = 16.0f * scale;
    const float iconGap   = iconTex ? ImGui::GetStyle().ItemSpacing.x : 0.0f;
    const float textH     = ImGui::GetTextLineHeight();

    float totalTextW = 0.0f;
    std::vector<float> segWidths;
    segWidths.reserve(segments.size());
    for (const auto& seg : segments) {
        const float w = (!seg.text.empty())
            ? (font ? font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, seg.text.c_str()).x
                    : ImGui::CalcTextSize(seg.text.c_str()).x)
            : 0.0f;
        segWidths.push_back(w);
        totalTextW += w;
    }

    const float centerYLocal = iconTex
        ? (std::max)(iconSize * 0.5f, outlinePx + hCenterLocal)
        : (outlinePx + hCenterLocal);
    const float iconTopLocal = centerYLocal - iconSize * 0.5f;
    const float textTopLocal = centerYLocal - hCenterLocal;
    const float rowH = (std::max)(
        iconTex ? (centerYLocal + iconSize * 0.5f) : 0.0f,
        textTopLocal + textH + outlinePx);
    const float rowW = (iconTex ? (iconSize + iconGap) : 0.0f) + totalTextW + outlinePx * 2.0f;

    const ImVec2 rowOrigin = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(rowW, rowH));

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!dl) {
        return;
    }

    if (iconTex) {
        if (device) dl->AddCallback(&enableMipLinearCallback, device);
        dl->AddImage(
            reinterpret_cast<ImTextureID>(iconTex),
            ImVec2(rowOrigin.x, rowOrigin.y + iconTopLocal),
            ImVec2(rowOrigin.x + iconSize, rowOrigin.y + iconTopLocal + iconSize));
        if (device) dl->AddCallback(&disableMipFilterCallback, device);
    }

    constexpr float kDirs[8][2] = {
        {-1.0f, -1.0f}, {0.0f, -1.0f}, {1.0f, -1.0f},
        {-1.0f,  0.0f},                {1.0f,  0.0f},
        {-1.0f,  1.0f}, {0.0f,  1.0f}, {1.0f,  1.0f},
    };

    float curX = rowOrigin.x + (iconTex ? (iconSize + iconGap) : 0.0f) + outlinePx;
    const float textY = rowOrigin.y + textTopLocal;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const auto& seg = segments[i];
        if (!seg.text.empty()) {
            const ImU32 fgCol = seg.color | (0xFFu << IM_COL32_A_SHIFT);
            const ImU32 outCol = IM_COL32(0, 0, 0, 255);
            for (const auto& d : kDirs) {
                dl->AddText(
                    font,
                    fontSize,
                    ImVec2(curX + d[0] * outlinePx, textY + d[1] * outlinePx),
                    outCol,
                    seg.text.c_str());
            }
            dl->AddText(font, fontSize, ImVec2(curX, textY), fgCol, seg.text.c_str());
        }
        curX += segWidths[i];
    }
}

void drawGrabHandCursor(ImDrawList* fg, ImVec2 pos) noexcept {
    if (!fg) {
        return;
    }
    const ImU32 fill   = IM_COL32(255, 255, 255, 255);
    const ImU32 border = IM_COL32(20, 24, 31, 255);

    const ImVec2 palmMin(pos.x - 6.0f, pos.y - 3.0f);
    const ImVec2 palmMax(pos.x + 7.0f, pos.y + 8.0f);
    fg->AddRectFilled(palmMin, palmMax, fill, 4.0f);
    fg->AddRect(palmMin, palmMax, border, 4.0f, 0, 1.5f);

    for (int i = 0; i < 4; ++i) {
        const float fx = pos.x - 5.2f + i * 3.1f;
        const ImVec2 fMin(fx, pos.y - 7.0f);
        const ImVec2 fMax(fx + 2.8f, pos.y - 1.5f);
        fg->AddRectFilled(fMin, fMax, fill, 1.4f);
        fg->AddRect(fMin, fMax, border, 1.4f, 0, 1.2f);
    }

    const ImVec2 tMin(pos.x - 9.0f, pos.y - 1.0f);
    const ImVec2 tMax(pos.x - 4.5f, pos.y + 5.0f);
    fg->AddRectFilled(tMin, tMax, fill, 2.0f);
    fg->AddRect(tMin, tMax, border, 2.0f, 0, 1.2f);
}

// Talk time and mute rings: green, yellow-green, yellow, amber, orange, red, blended smoothly (0 = start).
ImU32 limitRingColor(float t) noexcept {
    struct Stop {
        float at;
        float r, g, b;
    };
    static constexpr Stop kStops[] = {
        {0.00f, 0x3F, 0xB9, 0x50}, // green
        {0.35f, 0x9B, 0xCB, 0x3C}, // yellow-green
        {0.55f, 0xF2, 0xD0, 0x3B}, // yellow
        {0.72f, 0xEF, 0x9F, 0x27}, // amber
        {0.86f, 0xE8, 0x6A, 0x33}, // orange
        {1.00f, 0xE2, 0x4B, 0x4A}, // red
    };
    t = std::clamp(t, 0.0f, 1.0f);
    for (std::size_t i = 1; i < std::size(kStops); ++i) {
        if (t <= kStops[i].at) {
            const Stop& a = kStops[i - 1];
            const Stop& b = kStops[i];
            const float u = (t - a.at) / (b.at - a.at);
            return IM_COL32(static_cast<int>(a.r + (b.r - a.r) * u), static_cast<int>(a.g + (b.g - a.g) * u),
                            static_cast<int>(a.b + (b.b - a.b) * u), 255);
        }
    }
    return IM_COL32(0xE2, 0x4B, 0x4A, 255);
}

float limitRingRadius(float iconSize) noexcept { return iconSize * 0.56f; }
float limitRingThickness(float iconSize) noexcept { return (std::max)(2.0f, iconSize * 0.08f); }

// Room the ring takes around the icon centre (its outer edge, track included), shown or not.
float limitRingOuterRadius(float iconSize) noexcept {
    return limitRingRadius(iconSize) + (limitRingThickness(iconSize) + 1.0f) * 0.5f;
}

// Moves a box (top-left `pos`, `size`) the shortest way until no part of it is within `radius` of `c`.
ImVec2 keepBoxOutsideCircle(ImVec2 pos, ImVec2 size, ImVec2 c, float radius) noexcept {
    for (int i = 0; i < 64; ++i) {
        const float qx = std::clamp(c.x, pos.x, pos.x + size.x);
        const float qy = std::clamp(c.y, pos.y, pos.y + size.y);
        float dx = qx - c.x;
        float dy = qy - c.y;
        const float d = std::sqrt(dx * dx + dy * dy);
        if (d >= radius) {
            break;
        }
        if (d < 0.001f) {
            // The icon centre is inside the box: move the box the way its own centre lies (up by default).
            dx = (pos.x + size.x * 0.5f) - c.x;
            dy = (pos.y + size.y * 0.5f) - c.y;
            const float len = std::sqrt(dx * dx + dy * dy);
            if (len < 0.001f) {
                dx = 0.0f;
                dy = -1.0f;
            } else {
                dx /= len;
                dy /= len;
            }
            pos.x += dx * (radius + size.x * 0.5f);
            pos.y += dy * (radius + size.y * 0.5f);
            continue;
        }
        const float push = (radius - d) + 0.5f;
        pos.x += dx / d * push;
        pos.y += dy / d * push;
    }
    return pos;
}

// With F11 open, a small four-arrow badge on the corner of what can be dragged (instead of a frame).
void drawMoveBadge(ImDrawList* dl, ImVec2 at) noexcept {
    if (!dl) {
        return;
    }
    const float r = 7.5f;
    const float a = r * 0.62f;
    const float h = r * 0.30f;
    const ImU32 ink = IM_COL32(240, 244, 250, 255);
    dl->PushClipRectFullScreen();
    dl->AddCircleFilled(at, r, IM_COL32(20, 26, 36, 225), 20);
    dl->AddCircle(at, r, IM_COL32(225, 232, 242, 200), 20, 1.0f);
    dl->AddLine(ImVec2(at.x - a + h, at.y), ImVec2(at.x + a - h, at.y), ink, 1.3f);
    dl->AddLine(ImVec2(at.x, at.y - a + h), ImVec2(at.x, at.y + a - h), ink, 1.3f);
    dl->AddTriangleFilled(ImVec2(at.x - a, at.y), ImVec2(at.x - a + h, at.y - h), ImVec2(at.x - a + h, at.y + h), ink);
    dl->AddTriangleFilled(ImVec2(at.x + a, at.y), ImVec2(at.x + a - h, at.y + h), ImVec2(at.x + a - h, at.y - h), ink);
    dl->AddTriangleFilled(ImVec2(at.x, at.y - a), ImVec2(at.x + h, at.y - a + h), ImVec2(at.x - h, at.y - a + h), ink);
    dl->AddTriangleFilled(ImVec2(at.x, at.y + a), ImVec2(at.x - h, at.y + a - h), ImVec2(at.x + h, at.y + a - h), ink);
    dl->PopClipRect();
}

// Ring around the microphone icon: a faint track and an arc clockwise from the top, `fill` of the way.
void drawLimitRing(ImDrawList* dl, ImVec2 center, float iconSize, float fill, ImU32 color) noexcept {
    if (!dl) {
        return;
    }
    const float r = limitRingRadius(iconSize);
    const float thick = limitRingThickness(iconSize);
    dl->PushClipRectFullScreen();
    dl->AddCircle(center, r, IM_COL32(0, 0, 0, 110), 48, thick + 1.0f);
    if (fill > 0.002f) {
        constexpr float kTop = -1.5707963f;
        dl->PathArcTo(center, r, kTop, kTop + 6.2831853f * (std::min)(fill, 1.0f), 48);
        dl->PathStroke(color, 0, thick);
    }
    dl->PopClipRect();
}

bool updateHudDragCursor(bool menuOpen, bool& draggingFlag) noexcept {
    if (!menuOpen) {
        draggingFlag = false;
        return false;
    }

    const bool hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    const bool leftDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    if (!leftDown) {
        draggingFlag = false;
    } else if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        draggingFlag = true;
    }

    if (draggingFlag) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_None);
        drawGrabHandCursor(ImGui::GetForegroundDrawList(), ImGui::GetMousePos());
        return true;
    }
    if (hovered) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    return false;
}

} // namespace

HudOverlay& HudOverlay::instance() noexcept {
    static auto* inst = new HudOverlay();
    return *inst;
}

void HudOverlay::setSaMpConfigPath(const std::filesystem::path& cfgPath) {
    saMpCfgPath_ = cfgPath;
    hasCfgMtime_ = false;
    lastCfgCheckMs_ = 0;
    loggedInitialFontsize_ = false;
}

float HudOverlay::computeSampNametagHeight(int screenWidthPx, int saMpFontSize) noexcept {
    int base = 14;
    if (screenWidthPx >= 1600) {
        base = 20;
    } else if (screenWidthPx >= 1400) {
        base = 18;
    } else if (screenWidthPx >= 1024) {
        base = 16;
    }
    return static_cast<float>(base + 2 * saMpFontSize - 2);
}

float HudOverlay::computeOverheadIconCenterY(
    float projectedY,
    float hSamp,
    float outerHalfHeight,
    int   overheadHeightPx,
    float distScale) noexcept {
    const float nameTop = projectedY + 17.0f - hSamp;
    const float extraPx = static_cast<float>(std::clamp(overheadHeightPx, 0, 60)) * distScale;
    return nameTop - 3.0f - extraPx - outerHalfHeight;
}

std::uint32_t HudOverlay::argbToImU32FullAlpha(std::uint32_t argb) noexcept {
    const std::uint32_t r = (argb >> 16u) & 0xFFu;
    const std::uint32_t g = (argb >> 8u) & 0xFFu;
    const std::uint32_t b = argb & 0xFFu;
    return IM_COL32(r, g, b, 255u);
}

bool HudOverlay::updateVoiceStatusOverheadWindow(
    bool voiceConnected,
    bool transmittingNow,
    std::chrono::steady_clock::time_point now) noexcept {
    if (!voiceConnected) {
        txPersistenceActive_ = false;
        lastLocalTxTime_ = {};
        return false;
    }
    if (transmittingNow) {
        txPersistenceActive_ = true;
        lastLocalTxTime_ = now;
        return true;
    }
    if (txPersistenceActive_) {
        if ((now - lastLocalTxTime_) <= std::chrono::seconds(3)) {
            return true;
        }
        txPersistenceActive_ = false;
    }
    return false;
}

void HudOverlay::refreshSaMpFontSizeIfNeeded() noexcept {
    if (saMpCfgPath_.empty()) {
        return;
    }
    const std::uint64_t nowMs = GetTickCount64();
    if (lastCfgCheckMs_ != 0 && (nowMs - lastCfgCheckMs_) < 2000u) {
        return;
    }
    lastCfgCheckMs_ = nowMs;

    std::error_code ec;
    if (!std::filesystem::exists(saMpCfgPath_, ec)) {
        return;
    }
    const auto mt = std::filesystem::last_write_time(saMpCfgPath_, ec);
    if (ec) {
        return;
    }
    if (!hasCfgMtime_ || mt != lastCfgMtime_) {
        hasCfgMtime_ = true;
        lastCfgMtime_ = mt;
        const int parsed = parseSaMpFontSizeFromCfg(saMpCfgPath_);
        if (!loggedInitialFontsize_ || parsed != cachedSaMpFontSize_) {
            cachedSaMpFontSize_ = parsed;
            loggedInitialFontsize_ = true;
            SVPLUS_LOG_INF_CAT("render", "Read sa-mp.cfg fontsize=%d", cachedSaMpFontSize_);
        }
    }
}

void HudOverlay::render(config::ClientConfig& cfg,
                        const Localization& loc,
                        const UiTextures& textures,
                        bool menuOpen,
                        bool& outConfigDirty) {
    const auto& samp = samp::SampBridge::instance();
    const auto now = std::chrono::steady_clock::now();
    if (!samp.isConnected()) {
        (void)updateVoiceStatusOverheadWindow(false, false, now);
    } else {
        (void)updateVoiceStatusOverheadWindow(
            net::VoiceClient::instance().isVoiceConnected() && samp.isLocalPlayerSpawned(),
            audio::CaptureEngine::instance().isTransmitting(),
            now);
    }
    if (!samp.isConnected() || samp.isGameMenuOpen() || samp.isScoreboardOpen()) {
        draggingMicro_ = false;
        draggingSpeakerList_ = false;
        draggingChannelBox_ = false;
        prevMenuOpen_ = menuOpen;
        return;
    }

    bool dirty = false;
    const auto speakersSnap = (cfg.showSpeakerList || cfg.showOverheadIcons)
        ? audio::PlaybackEngine::instance().activeSpeakersSnapshot()
        : nullptr;
    const std::vector<audio::ActiveSpeakerInfo> emptySpeakers{};
    const auto& speakers = speakersSnap ? *speakersSnap : emptySpeakers;

    const bool showMic = cfg.showMicroIcon && (menuOpen || samp.isLocalPlayerSpawned());
    const bool deafened = audio::PlaybackEngine::instance().isDeafened();
    if (showMic || deafened) {
        renderMicroIcon(cfg, textures, showMic, deafened, menuOpen, dirty);
    } else {
        draggingMicro_ = false;
    }
    if (cfg.showChannelBox) {
        renderChannelBox(cfg, loc, menuOpen, dirty);
    } else {
        draggingChannelBox_ = false;
    }
    if (cfg.showSpeakerList) {
        renderSpeakerList(cfg, loc, textures, speakers, menuOpen, dirty);
    } else {
        draggingSpeakerList_ = false;
    }
    if (cfg.showOverheadIcons) {
        renderOverhead3DIcons(cfg, textures, speakers);
    }
    renderUpdateNotice(cfg, loc, menuOpen);

    prevMenuOpen_ = menuOpen;
    if (dirty) {
        outConfigDirty = true;
    }
}

void HudOverlay::renderUpdateNotice(const config::ClientConfig& cfg, const Localization& loc, bool menuOpen) {
    constexpr float kShowSeconds = 12.0f;
    if (updateNoticeDone_) {
        return;
    }
    auto& updater = platform::UpdateChecker::instance();
    const auto& samp = samp::SampBridge::instance();
    const auto now = std::chrono::steady_clock::now();
    if (updateNoticeStart_.time_since_epoch().count() == 0) {
        if (!updater.updateAvailable() || !samp.isLocalPlayerSpawned() || menuOpen) {
            return;
        }
        updateNoticeStart_ = now;
    }
    const float t = std::chrono::duration<float>(now - updateNoticeStart_).count();
    if (t >= kShowSeconds || menuOpen) {
        updateNoticeDone_ = true; // opening F11 shows the full notice with its buttons
        return;
    }
    const float alpha = std::clamp((std::min)(t / 0.4f, (kShowSeconds - t) / 1.0f), 0.0f, 1.0f);
    char text[192];
    std::snprintf(text, sizeof(text), loc.tr(TextKey::UpdateHudNoticeFmt), updater.latestVersion().c_str(),
                  config::formatVirtualKeyName(cfg.menuHotkey).c_str());
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.06f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.72f * alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 8.0f));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##SvPlusUpdateNotice", nullptr, kFlags)) {
        ImGui::TextColored(ImVec4(0.96f, 0.80f, 0.28f, 1.0f), "%s", text);
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
}

void HudOverlay::renderMicroIcon(config::ClientConfig& cfg,
                                 const UiTextures& textures,
                                 bool showMic,
                                 bool deafened,
                                 bool menuOpen,
                                 bool& dirty) {
    const auto& capture = audio::CaptureEngine::instance();
    const bool transmitting = capture.isTransmitting();
    const bool micMuted = capture.isServerMuted() || !cfg.microEnable || !capture.hasMicrophone();
    renderMicroStatusWithState(cfg, textures, showMic, transmitting, micMuted, deafened, menuOpen, dirty);
}

void HudOverlay::renderMicroStatusWithState(config::ClientConfig& cfg,
                                            const UiTextures& textures,
                                            bool showMic,
                                            bool transmitting,
                                            bool micMuted,
                                            bool deafened,
                                            bool menuOpen,
                                            bool& dirty) {
    if (!showMic && !deafened) {
        draggingMicro_ = false;
        return;
    }
    const auto& io = ImGui::GetIO();

    const float dispW = (std::max)(1.0f, io.DisplaySize.x);
    const float dispH = (std::max)(1.0f, io.DisplaySize.y);
    const float fracX = config::resolveHudAxisFraction(cfg.microIconX, dispW, config::kDefaultMicroIconX, dirty);
    const float fracY = config::resolveHudAxisFraction(cfg.microIconY, dispH, config::kDefaultMicroIconY, dirty);

    const float iconSize = 42.0f * std::clamp(cfg.microIconScale, config::kMinMicroIconScale, config::kMaxMicroIconScale);
    const ImVec2 targetPos(
        std::clamp(fracX * dispW, 0.0f, (std::max)(0.0f, dispW - iconSize)),
        std::clamp(fracY * dispH, 0.0f, (std::max)(0.0f, dispH - iconSize)));

    const bool applyPosNow = !menuOpen || forceResetMicroPos_ || (menuOpen && !prevMenuOpen_);
    forceResetMicroPos_ = false;
    ImGui::SetNextWindowPos(targetPos, applyPosNow ? ImGuiCond_Always : ImGuiCond_Once);

    ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoSavedSettings;
    flags |= ImGuiWindowFlags_NoBackground; // with F11 open a move badge marks it, no frame
    if (!menuOpen) {
        flags |= ImGuiWindowFlags_NoInputs;
    }

    if (ImGui::Begin("##SvPlusMicroIcon", nullptr, flags)) {
        const bool wasDrag = draggingMicro_;
        updateHudDragCursor(menuOpen, draggingMicro_);

        IDirect3DDevice9* device = D3D9Hook::instance().device();
        if (showMic) {
            IDirect3DTexture9* tex = textures.microPassive;
            if (micMuted) {
                tex = textures.microMuted;
            } else if (transmitting) {
                tex = textures.microActive;
            }

            if (tex) {
                drawIconWithMipFilter(tex, ImVec2(iconSize, iconSize), device);
                {
                    const ImVec2 iMin = ImGui::GetItemRectMin();
                    const ImVec2 iMax = ImGui::GetItemRectMax();
                    microIconMinX_ = iMin.x;
                    microIconMinY_ = iMin.y;
                    microIconMaxX_ = iMax.x;
                    microIconMaxY_ = iMax.y;
                    microIconFrame_ = ImGui::GetFrameCount();
                }
                {
                    // Talk time cap (1.8.0+ servers): while you talk, a ring fills from the first moment to
                    // the cap, green to red. During a timed server mute the ring empties until the mute
                    // ends, red back to green.
                    const auto& voiceCl = net::VoiceClient::instance();
                    const ImVec2 iMin = ImGui::GetItemRectMin();
                    const ImVec2 iMax = ImGui::GetItemRectMax();
                    const ImVec2 center((iMin.x + iMax.x) * 0.5f, (iMin.y + iMax.y) * 0.5f);
                    ImDrawList* rdl = ImGui::GetWindowDrawList();
                    const std::uint32_t limitMs = voiceCl.talkLimitMs();
                    const auto nowTp = std::chrono::steady_clock::now();
                    if (limitMs > 0u && transmitting && !micMuted) {
                        if (talkCapStart_.time_since_epoch().count() == 0) {
                            talkCapStart_ = nowTp;
                        }
                        const float elapsed = std::chrono::duration<float, std::milli>(nowTp - talkCapStart_).count();
                        const float frac = std::clamp(elapsed / static_cast<float>(limitMs), 0.0f, 1.0f);
                        drawLimitRing(rdl, center, iconSize, frac, limitRingColor(frac));
                    } else {
                        talkCapStart_ = {};
                    }
                    if (audio::CaptureEngine::instance().isServerMuted()) {
                        const std::uint32_t leftMs = voiceCl.muteRemainingMs();
                        const std::uint32_t totalMs = voiceCl.muteTotalMs();
                        if (leftMs > 0u && totalMs > 0u) {
                            const float left = std::clamp(static_cast<float>(leftMs) / static_cast<float>(totalMs), 0.0f, 1.0f);
                            drawLimitRing(rdl, center, iconSize, left, limitRingColor(left));
                        }
                    }
                }
                // Voice detection: a small badge says whether it waits for speech, transmits, is
                // paused (a key held by hand, or the game paused) or still needs a key. Nothing in other modes.
                const auto& capture = audio::CaptureEngine::instance();
                const auto& voice = net::VoiceClient::instance();
                if (!micMuted && cfg.talkMode == config::TalkMode::VoiceActivation && voice.isAllowVoiceDetection() &&
                    voice.isVoiceConnected()) {
                    enum class Badge { Armed, Detected, Paused, NeedKey };
                    Badge badge = Badge::Armed;
                    if (capture.voiceActivationKeyInUse() == 0u) {
                        badge = Badge::NeedKey;
                    } else if (capture.voiceDetectionPaused()) {
                        badge = Badge::Paused;
                    } else if (transmitting && capture.voiceDetected()) {
                        badge = Badge::Detected;
                    }
                    const ImVec2 iconMax = ImGui::GetItemRectMax();
                    const float r = iconSize * 0.19f;
                    const ImVec2 c(iconMax.x - r * 1.1f, iconMax.y - r * 1.1f);
                    const float u = r / 46.0f; // badge drawn on a 46-unit radius
                    ImU32 fill = IM_COL32(0x5D, 0xCA, 0xA5, 255);
                    ImU32 ink = IM_COL32(0x04, 0x34, 0x2C, 255);
                    if (badge == Badge::Detected) {
                        fill = IM_COL32(0x97, 0xC4, 0x59, 255);
                        ink = IM_COL32(0x17, 0x34, 0x04, 255);
                    } else if (badge == Badge::Paused || badge == Badge::NeedKey) {
                        fill = IM_COL32(0xEF, 0x9F, 0x27, 255);
                        ink = IM_COL32(0x41, 0x24, 0x02, 255);
                    }
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    dl->AddCircleFilled(c, r, fill, 24);
                    dl->AddCircle(c, r, IM_COL32(0x26, 0x26, 0x26, 255), 24, (std::max)(1.0f, 9.0f * u));
                    const float w = (std::max)(1.5f, 10.0f * u);
                    const auto bar = [&](float dx, float halfH) {
                        dl->AddLine(ImVec2(c.x + dx * u, c.y - halfH * u), ImVec2(c.x + dx * u, c.y + halfH * u), ink, w);
                    };
                    switch (badge) {
                        case Badge::Armed:    bar(-20.0f, 8.0f); bar(0.0f, 18.0f); bar(20.0f, 8.0f); break;
                        case Badge::Detected: bar(-20.0f, 14.0f); bar(0.0f, 24.0f); bar(20.0f, 14.0f); break;
                        case Badge::Paused:   bar(-12.0f, 18.0f); bar(12.0f, 18.0f); break;
                        case Badge::NeedKey:
                            dl->AddLine(ImVec2(c.x, c.y - 22.0f * u), ImVec2(c.x, c.y + 4.0f * u), ink, w * 1.2f);
                            dl->AddCircleFilled(ImVec2(c.x, c.y + 20.0f * u), 7.0f * u, ink, 12);
                            break;
                    }
                }
            } else {
                ImGui::TextColored(
                    transmitting ? ImVec4(0.2f, 0.9f, 0.4f, 1.0f) : ImVec4(0.8f, 0.8f, 0.8f, 1.0f),
                    "%s",
                    transmitting ? "[MIC ON]" : "[MIC]");
            }
        }

        if (deafened) {
            if (showMic) {
                ImGui::SameLine(0.0f, (std::max)(4.0f, iconSize * 0.14f));
            }
            if (textures.speakerDeaf) {
                drawIconWithMipFilter(textures.speakerDeaf, ImVec2(iconSize, iconSize), device);
            } else {
                ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "[DEAF]");
            }
        }

        if (menuOpen) {
            const ImVec2 currentPos = ImGui::GetWindowPos();
            if (std::fabs(currentPos.x - targetPos.x) > 1.0f || std::fabs(currentPos.y - targetPos.y) > 1.0f) {
                cfg.microIconX = std::clamp(currentPos.x / dispW, 0.0f, 1.0f);
                cfg.microIconY = std::clamp(currentPos.y / dispH, 0.0f, 1.0f);
                dirty = true;
            }
            if (wasDrag && !draggingMicro_) {
                SVPLUS_LOG_INF_CAT("ui", "HUD micro icon moved to (%.4f, %.4f)", cfg.microIconX, cfg.microIconY);
            }
            const ImVec2 badgeAt = (microIconFrame_ == ImGui::GetFrameCount())
                ? ImVec2(microIconMinX_ + 5.0f, microIconMinY_ + 5.0f)
                : ImVec2(ImGui::GetWindowPos().x + 8.0f, ImGui::GetWindowPos().y + 8.0f);
            drawMoveBadge(ImGui::GetWindowDrawList(), badgeAt);
        }
    }
    ImGui::End();
}

void HudOverlay::renderChannelBox(config::ClientConfig& cfg, const Localization& loc, bool menuOpen, bool& dirty) {
    const auto& capture = audio::CaptureEngine::instance();
    const auto& voice = net::VoiceClient::instance();
    const ImU32 sepCol = IM_COL32(200, 200, 200, 255);
    std::vector<ColoredSegment> segs;
    if (capture.isTransmitting() && voice.isServerPlus()) {
        if (const auto streams = voice.localSpeakerStreamsSnapshot()) {
            for (const auto& tag : *streams) {
                if (!isLocalStreamTagVisible(tag, {})) {
                    continue;
                }
                if (!segs.empty()) {
                    segs.push_back({" \xC2\xB7 ", sepCol}); // middle dot between channels
                }
                segs.push_back({tag.name, argbToImU32FullAlpha(tag.color)});
            }
        }
    }
    if (segs.empty()) {
        if (!menuOpen) {
            draggingChannelBox_ = false;
            return;
        }
        // F11 open: a sample so the box can be seen, styled and dragged.
        segs.push_back({loc.tr(TextKey::ChannelBoxPreview), IM_COL32(0xEE, 0xDD, 0x82, 255)});
    }

    const auto& io = ImGui::GetIO();
    const float dispW = (std::max)(1.0f, io.DisplaySize.x);
    const float dispH = (std::max)(1.0f, io.DisplaySize.y);

    // The microphone icon this frame (or where it would be when hidden) and the ring's room around it:
    // the box always stays outside it, with a small fixed gap, ring shown or not, 360 degrees around.
    float mMinX = 0.0f;
    float mMinY = 0.0f;
    float mMaxX = 0.0f;
    float mMaxY = 0.0f;
    if (microIconFrame_ == ImGui::GetFrameCount()) {
        mMinX = microIconMinX_;
        mMinY = microIconMinY_;
        mMaxX = microIconMaxX_;
        mMaxY = microIconMaxY_;
    } else {
        bool unused = false;
        const float iconSz = 42.0f * std::clamp(cfg.microIconScale, config::kMinMicroIconScale, config::kMaxMicroIconScale);
        float fx = cfg.microIconX;
        float fy = cfg.microIconY;
        const ImVec2 pad = ImGui::GetStyle().WindowPadding;
        mMinX = std::clamp(config::resolveHudAxisFraction(fx, dispW, config::kDefaultMicroIconX, unused) * dispW, 0.0f, dispW) + pad.x;
        mMinY = std::clamp(config::resolveHudAxisFraction(fy, dispH, config::kDefaultMicroIconY, unused) * dispH, 0.0f, dispH) + pad.y;
        mMaxX = mMinX + iconSz;
        mMaxY = mMinY + iconSz;
    }
    const float micSize = (std::max)(1.0f, mMaxX - mMinX);
    const ImVec2 micCenter((mMinX + mMaxX) * 0.5f, (mMinY + mMaxY) * 0.5f);
    const float keepOut = limitRingOuterRadius(micSize) + (std::max)(3.0f, micSize * 0.07f);

    const bool anchored = cfg.channelBoxX < 0.0f || cfg.channelBoxY < 0.0f;
    // In its default place and scale the box grows and shrinks with the microphone icon.
    const bool defaultScale = std::fabs(cfg.channelBoxScale - config::kDefaultSpeakerListScale) < 0.005f;
    const float micRatio = std::clamp(cfg.microIconScale, config::kMinMicroIconScale, config::kMaxMicroIconScale) /
                           config::kDefaultMicroIconScale;
    const float scale = (anchored && defaultScale)
        ? std::clamp(config::kDefaultSpeakerListScale * micRatio, 0.5f, config::kMaxSpeakerListScale)
        : std::clamp(cfg.channelBoxScale, config::kMinSpeakerListScale, config::kMaxSpeakerListScale);
    const float boxW = channelBoxW_ > 0.0f ? channelBoxW_ : 90.0f * scale;
    const float boxH = channelBoxH_ > 0.0f ? channelBoxH_ : 26.0f * scale;

    ImVec2 targetPos{};
    if (anchored) {
        // Centred above the ring's room; below it when there is no room above.
        float y = micCenter.y - keepOut - boxH;
        if (y < 0.0f) {
            y = micCenter.y + keepOut;
        }
        targetPos = ImVec2(std::clamp(micCenter.x - boxW * 0.5f, 0.0f, (std::max)(0.0f, dispW - boxW)),
                           std::clamp(y, 0.0f, (std::max)(0.0f, dispH - boxH)));
    } else {
        const float fracX = config::resolveHudAxisFraction(cfg.channelBoxX, dispW, 0.5f, dirty);
        const float fracY = config::resolveHudAxisFraction(cfg.channelBoxY, dispH, 0.5f, dirty);
        targetPos = ImVec2(std::clamp(fracX * dispW, 0.0f, (std::max)(0.0f, dispW - 40.0f)),
                           std::clamp(fracY * dispH, 0.0f, (std::max)(0.0f, dispH - 24.0f)));
    }
    targetPos = keepBoxOutsideCircle(targetPos, ImVec2(boxW, boxH), micCenter, keepOut);
    const bool applyPosNow = !menuOpen || forceResetChannelBoxPos_ || (menuOpen && !prevMenuOpen_) ||
                             (anchored && !draggingChannelBox_);
    forceResetChannelBoxPos_ = false;
    ImGui::SetNextWindowPos(targetPos, applyPosNow ? ImGuiCond_Always : ImGuiCond_Once);

    const int bgOpacity = std::clamp(cfg.channelBoxBgOpacity, 0, 100);
    ImGui::SetNextWindowBgAlpha(static_cast<float>(bgOpacity) / 100.0f);
    ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoSavedSettings;
    if (!menuOpen) {
        flags |= ImGuiWindowFlags_NoInputs;
    }
    if (bgOpacity == 0) {
        flags |= ImGuiWindowFlags_NoBackground;
    }
    const ImVec2 basePad = ImGui::GetStyle().WindowPadding;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(basePad.x * 0.5f, basePad.y * 0.5f)); // text close to the edges
    if (ImGui::Begin("##SvPlusChannelBox", nullptr, flags)) {
        const bool wasDrag = draggingChannelBox_;
        updateHudDragCursor(menuOpen, draggingChannelBox_);
        ImGui::SetWindowFontScale(scale);
        drawSpeakerListRow(nullptr, D3D9Hook::instance().device(), scale, segs);
        ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        // Never inside the ring's room, also while it is being dragged or the icon moves into it.
        const ImVec2 outside = keepBoxOutsideCircle(winPos, winSize, micCenter, keepOut);
        if (std::fabs(outside.x - winPos.x) > 0.5f || std::fabs(outside.y - winPos.y) > 0.5f) {
            ImGui::SetWindowPos(outside);
            winPos = outside;
        }
        channelBoxW_ = winSize.x;
        channelBoxH_ = winSize.y;
        if (menuOpen) {
            const bool moved = std::fabs(winPos.x - targetPos.x) > 1.0f || std::fabs(winPos.y - targetPos.y) > 1.0f;
            // Dragging it leaves the place above the microphone; Reset position brings it back.
            if (moved && (!anchored || draggingChannelBox_)) {
                cfg.channelBoxX = std::clamp(winPos.x / dispW, 0.0f, 1.0f);
                cfg.channelBoxY = std::clamp(winPos.y / dispH, 0.0f, 1.0f);
                dirty = true;
            }
            if (wasDrag && !draggingChannelBox_) {
                SVPLUS_LOG_INF_CAT("ui", "HUD channel box moved to (%.4f, %.4f)", cfg.channelBoxX, cfg.channelBoxY);
            }
            drawMoveBadge(ImGui::GetWindowDrawList(), winPos);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void HudOverlay::renderSpeakerList(config::ClientConfig& cfg,
                                   const Localization& loc,
                                   const UiTextures& textures,
                                   const std::vector<audio::ActiveSpeakerInfo>& speakers,
                                   bool menuOpen,
                                   bool& dirty) {
    const auto& samp = samp::SampBridge::instance();
    const bool localTalking = audio::CaptureEngine::instance().isTransmitting();
    const std::uint16_t localId = samp.getLocalPlayerId();
    const std::string localName = localTalking ? samp.getLocalPlayerName() : std::string{};
    const std::uint32_t localColor = localTalking ? samp.getPlayerColorArgb(localId) : 0xFFFFFFFFu;
    const auto& voice = net::VoiceClient::instance();
    const bool serverIsPlus = voice.isServerPlus();
    const auto localStreams = localTalking ? voice.localSpeakerStreamsSnapshot() : nullptr;
    const std::span<const net::LocalSpeakerStreamTag> localSpan = localStreams
        ? std::span<const net::LocalSpeakerStreamTag>(*localStreams)
        : std::span<const net::LocalSpeakerStreamTag>{};

    renderSpeakerListWithState(
        cfg,
        loc,
        textures,
        localTalking,
        localId,
        localName,
        localColor,
        localSpan,
        serverIsPlus,
        speakers,
        [&samp](std::uint16_t pid) { return samp.getPlayerColorArgb(pid); },
        menuOpen,
        dirty);
}

void HudOverlay::renderSpeakerListWithState(config::ClientConfig& cfg,
                                            const Localization& loc,
                                            const UiTextures& textures,
                                            bool localTalking,
                                            std::uint16_t localId,
                                            std::string_view localName,
                                            std::uint32_t localColorArgb,
                                            std::span<const net::LocalSpeakerStreamTag> localStreams,
                                            bool serverIsPlus,
                                            const std::vector<audio::ActiveSpeakerInfo>& speakers,
                                            const std::function<std::uint32_t(std::uint16_t)>& resolvePlayerColor,
                                            bool menuOpen,
                                            bool& dirty,
                                            const std::function<bool(std::uint32_t)>& isGlobalStreamJoined) {
    const bool showLocalRow = shouldShowLocalSpeakerRow(
        localTalking, serverIsPlus, localStreams, isGlobalStreamJoined);

    if (speakers.empty() && !showLocalRow && !menuOpen) {
        draggingSpeakerList_ = false;
        return;
    }

    const auto& io = ImGui::GetIO();
    const float dispW = (std::max)(1.0f, io.DisplaySize.x);
    const float dispH = (std::max)(1.0f, io.DisplaySize.y);
    const float fracX = config::resolveHudAxisFraction(cfg.speakerListX, dispW, config::kDefaultSpeakerListX, dirty);
    const float fracY = config::resolveHudAxisFraction(cfg.speakerListY, dispH, config::kDefaultSpeakerListY, dirty);
    const ImVec2 targetPos(
        std::clamp(fracX * dispW, 0.0f, (std::max)(0.0f, dispW - 40.0f)),
        std::clamp(fracY * dispH, 0.0f, (std::max)(0.0f, dispH - 24.0f)));

    const bool applyPosNow = !menuOpen || forceResetSpeakerListPos_ || (menuOpen && !prevMenuOpen_);
    forceResetSpeakerListPos_ = false;
    ImGui::SetNextWindowPos(targetPos, applyPosNow ? ImGuiCond_Always : ImGuiCond_Once);

    const int bgOpacity = cfg.speakerListBg ? std::clamp(cfg.speakerListBgOpacity, 0, 100) : 0;
    ImGui::SetNextWindowBgAlpha(static_cast<float>(bgOpacity) / 100.0f);
    ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoSavedSettings;
    if (!menuOpen) {
        flags |= ImGuiWindowFlags_NoInputs;
    }
    if (bgOpacity == 0) {
        flags |= ImGuiWindowFlags_NoBackground;
    }

    if (ImGui::Begin("##SvPlusSpeakerList", nullptr, flags)) {
        const bool wasDrag = draggingSpeakerList_;
        updateHudDragCursor(menuOpen, draggingSpeakerList_);

        const float scale = std::clamp(cfg.speakerListScale, config::kMinSpeakerListScale, config::kMaxSpeakerListScale);
        IDirect3DDevice9* device = D3D9Hook::instance().device();
        ImGui::SetWindowFontScale(scale);

        const char* hdrText = loc.tr(TextKey::SpeakerListHeader);
        if (cfg.speakerListHeader) {
            ImGui::TextColored(ImVec4(1.0f, 224.0f / 255.0f, 138.0f / 255.0f, 1.0f),
                               "%s", hdrText);
        }

        if (showLocalRow) {
            const ImU32 localCol = argbToImU32FullAlpha(localColorArgb);

            std::string displayName(localName);
            if (displayName.empty()) {
                displayName = (localId != protocol::kInvalidPlayerId)
                    ? ("Player " + std::to_string(localId))
                    : "Player";
            }

            char prefix[256]{};
            if (localId != protocol::kInvalidPlayerId) {
                std::snprintf(prefix, sizeof(prefix), "[%u] %s",
                              static_cast<unsigned>(localId),
                              displayName.c_str());
            } else {
                std::snprintf(prefix, sizeof(prefix), "%s", displayName.c_str());
            }

            std::vector<ColoredSegment> segs;
            segs.push_back({prefix, localCol});
            for (const auto& tag : localStreams) {
                if (!isLocalStreamTagVisible(tag, isGlobalStreamJoined)) {
                    continue;
                }
                segs.push_back({" [", localCol});
                segs.push_back({tag.name, argbToImU32FullAlpha(tag.color)});
                segs.push_back({"]", localCol});
            }
            drawSpeakerListRow(textures.microActive, device, scale, segs);
        }

        const ImU32 blockedCol = argbToImU32FullAlpha(protocol::kBlockedAccentArgb);
        const std::size_t maxSpeakers = static_cast<std::size_t>(std::clamp(cfg.speakerListMax, 1, 15));
        const std::size_t limit = (std::min)(speakers.size(), maxSpeakers);
        for (std::size_t i = 0; i < limit; ++i) {
            const auto& sp = speakers[i];
            const ImU32 playerCol = argbToImU32FullAlpha(
                resolvePlayerColor ? resolvePlayerColor(sp.playerId) : 0xFFFFFFFFu);

            char prefix[256]{};
            std::snprintf(prefix, sizeof(prefix), "[%u] %s",
                          static_cast<unsigned>(sp.playerId),
                          sp.playerName.c_str());

            std::vector<ColoredSegment> segs;
            segs.push_back({prefix, playerCol});

            if (!sp.streams.empty()) {
                for (const auto& tag : sp.streams) {
                    if (tag.name.empty() || tag.color == 0u) {
                        continue;
                    }
                    segs.push_back({" [", playerCol});
                    segs.push_back({tag.name, argbToImU32FullAlpha(tag.color)});
                    segs.push_back({"]", playerCol});
                }
            } else if (!sp.streamName.empty() && sp.streamColor != 0u) {
                segs.push_back({" [", playerCol});
                segs.push_back({sp.streamName, argbToImU32FullAlpha(sp.streamColor)});
                segs.push_back({"]", playerCol});
            }

            if (sp.blocked) {
                segs.push_back({" [", playerCol});
                segs.push_back({loc.tr(TextKey::SpeakerBlockedTag), blockedCol});
                segs.push_back({"]", playerCol});
            }

            drawSpeakerListRow(textures.streamIconTexture(sp.iconId, sp.blocked), device, scale, segs);
        }

        // Empty draggable box when header OFF and nobody is speaking: exact WxH of SpeakerListHeader.
        if (menuOpen && !cfg.speakerListHeader && !showLocalRow && limit == 0) {
            const ImVec2 hdrSz = ImGui::CalcTextSize(hdrText);
            const float boxH = (std::max)(16.0f * scale, hdrSz.y);
            ImGui::Dummy(ImVec2(std::ceil(hdrSz.x), boxH));
            if (bgOpacity == 0) {
                if (ImDrawList* dl = ImGui::GetWindowDrawList()) {
                    const ImVec2 wMin  = ImGui::GetWindowPos();
                    const ImVec2 wSize = ImGui::GetWindowSize();
                    const ImVec2 wMax(wMin.x + wSize.x, wMin.y + wSize.y);
                    const float rounding = ImGui::GetStyle().WindowRounding;
                    dl->AddRect(
                        ImVec2(wMin.x + 0.5f, wMin.y + 0.5f),
                        ImVec2(wMax.x - 0.5f, wMax.y - 0.5f),
                        IM_COL32(20, 26, 36, 185),
                        rounding,
                        0,
                        1.0f);
                    dl->AddRect(
                        ImVec2(wMin.x + 1.5f, wMin.y + 1.5f),
                        ImVec2(wMax.x - 1.5f, wMax.y - 1.5f),
                        IM_COL32(225, 232, 242, 185),
                        (std::max)(0.0f, rounding - 1.0f),
                        0,
                        1.0f);
                }
            }
        }

        if (menuOpen) {
            const ImVec2 currentPos = ImGui::GetWindowPos();
            if (std::fabs(currentPos.x - targetPos.x) > 1.0f || std::fabs(currentPos.y - targetPos.y) > 1.0f) {
                cfg.speakerListX = std::clamp(currentPos.x / dispW, 0.0f, 1.0f);
                cfg.speakerListY = std::clamp(currentPos.y / dispH, 0.0f, 1.0f);
                dirty = true;
            }
            if (wasDrag && !draggingSpeakerList_) {
                SVPLUS_LOG_INF_CAT("ui", "HUD speaker list moved to (%.4f, %.4f)", cfg.speakerListX, cfg.speakerListY);
            }
            drawMoveBadge(ImGui::GetWindowDrawList(), ImGui::GetWindowPos());
        }
    }
    ImGui::End();
}

void HudOverlay::renderOverhead3DIcons(const config::ClientConfig& cfg,
                                       const UiTextures& textures,
                                       const std::vector<audio::ActiveSpeakerInfo>& speakers) {
    if (!textures.speaker && !textures.speakerBlocked && !textures.speakerDeaf && !textures.microMissing) {
        return;
    }

    const auto& voice = net::VoiceClient::instance();
    const bool showStatusWindow =
        voice.isServerPlus() &&
        voice.isVoiceStatusEnabled() &&
        txPersistenceActive_ &&
        (textures.speakerDeaf || textures.microMissing);

    if (speakers.empty() && !showStatusWindow) {
        return;
    }

    refreshSaMpFontSizeIfNeeded();

    const auto& samp = samp::SampBridge::instance();
    const auto& io   = ImGui::GetIO();

    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    if (!draw) {
        return;
    }

    const int screenW = tryReadRsGlobalScreenWidth(static_cast<int>(io.DisplaySize.x));
    const float hSamp = computeSampNametagHeight(screenW, cachedSaMpFontSize_);

    float camPos[3]{};
    const bool hasCam = samp.getCameraWorldPosition(camPos);

    IDirect3DDevice9* device = D3D9Hook::instance().device();
    bool mipEnabled = false;

    auto drawWorldOverheadIcon = [&](IDirect3DTexture9* iconTex, const float worldPos[3], float dist) {
        if (!iconTex) {
            return;
        }
        float tagWorld[3]{
            worldPos[0],
            worldPos[1],
            worldPos[2] + dist * 0.0475f + 0.2f
        };
        float screenPos[2]{};
        float projDist = 0.0f;
        if (!samp.worldToScreen(tagWorld, screenPos, &projDist)) {
            return;
        }
        if (dist <= 0.0f) {
            dist = projDist;
        }
        if (!mipEnabled && device) {
            draw->AddCallback(&enableMipLinearCallback, device);
            mipEnabled = true;
        }

        const float distScale = std::clamp(18.0f / (std::max)(4.0f, dist), 0.45f, 1.35f);
        const float halfSize  = 14.0f * std::clamp(cfg.speakerIconScale, config::kMinSpeakerIconScale, config::kMaxSpeakerIconScale) * distScale;
        const float iconSize  = 2.0f * halfSize;
        const int   bgOpacity = std::clamp(cfg.overheadIconBgOpacity, 0, 100);
        const float outerHalf = (bgOpacity > 0) ? (0.62f * iconSize) : halfSize;
        const ImVec2 center(
            screenPos[0],
            computeOverheadIconCenterY(screenPos[1], hSamp, outerHalf, cfg.overheadIconHeight, distScale));

        float iconHalf = halfSize;
        if (bgOpacity > 0) {
            const float discRadius  = outerHalf;
            const int   discAlpha   = (255 * bgOpacity + 50) / 100;
            const int   borderAlpha = (discAlpha * 40 + 50) / 100;
            iconHalf = 0.78f * discRadius;

            draw->AddCircleFilled(center, discRadius, IM_COL32(30, 30, 30, discAlpha), 24);
            draw->AddCircle(center, discRadius, IM_COL32(0, 0, 0, borderAlpha), 24, 1.0f);
        }

        draw->AddImage(
            reinterpret_cast<ImTextureID>(iconTex),
            ImVec2(center.x - iconHalf, center.y - iconHalf),
            ImVec2(center.x + iconHalf, center.y + iconHalf));
    };

    std::array<bool, samp::kMaxPlayerSlots> activeSpeakerSlots{};
    for (const auto& sp : speakers) {
        if (sp.playerId < activeSpeakerSlots.size()) {
            activeSpeakerSlots[sp.playerId] = true;
        }
        float worldPos[3]{};
        if (!samp.getRemotePlayerHeadBonePosition(sp.playerId, worldPos)) {
            continue;
        }

        float dist = 0.0f;
        if (hasCam) {
            const float dx = worldPos[0] - camPos[0];
            const float dy = worldPos[1] - camPos[1];
            const float dz = worldPos[2] - camPos[2];
            dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        } else {
            float dummyScreen[2]{};
            if (!samp.worldToScreen(worldPos, dummyScreen, &dist)) {
                continue;
            }
        }
        if (dist > 60.0f) {
            continue;
        }
        drawWorldOverheadIcon(textures.streamIconTexture(sp.iconId, sp.blocked), worldPos, dist);
    }

    if (showStatusWindow) {
        const auto nametagCtx = samp.beginNametagIconFrame(hasCam ? camPos : nullptr);
        if (nametagCtx.valid) {
            for (std::uint16_t pid = 0; pid < static_cast<std::uint16_t>(samp::kMaxPlayerSlots); ++pid) {
                if (pid == nametagCtx.localPlayerId || activeSpeakerSlots[pid]) {
                    continue;
                }
                const auto vState = voice.playerVoiceState(pid);
                if (vState == protocol::PlayerVoiceState::Ok) {
                    continue;
                }
                IDirect3DTexture9* statusTex = (vState == protocol::PlayerVoiceState::CannotHear)
                    ? textures.speakerDeaf
                    : textures.microMissing;
                if (!statusTex) {
                    continue;
                }
                float camDist = 0.0f;
                float worldPos[3]{};
                if (!samp.shouldShowRemoteNametagIconInFrame(nametagCtx, pid, 30.0f, &camDist, worldPos)) {
                    continue;
                }
                drawWorldOverheadIcon(statusTex, worldPos, camDist);
            }
        }
    }

    if (mipEnabled && device) {
        draw->AddCallback(&disableMipFilterCallback, device);
    }
}

} // namespace svplus::client::ui
