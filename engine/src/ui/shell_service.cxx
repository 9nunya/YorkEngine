#include "engine/ui/shell_service.hxx"

#include <algorithm>
#include <array>
#include <cstdio>

#include "engine/net/network_service.hxx"

namespace york::engine {
    namespace {
        constexpr std::array<ShellUiInfo, 4> kInfos{{
            {ShellUi::DebugPanel, "DebugPanel", true, "F9 panel: client output, warnings, errors, network."},
            {ShellUi::KickNotice, "KickNotice", false, "Shown when the server kicks or drops this player."},
            {ShellUi::ErrorNotice, "ErrorNotice", false, "Toast for errors the server reports to this player."},
            {ShellUi::LoadingScreen, "LoadingScreen", false, "Default loading screen while the engine boots. Switch it off to draw your own."},
        }};
        constexpr float kRowHeight = 15.0f;
        constexpr float kHeader = 26.0f;
        constexpr glm::vec3 kWhite{0.92f}, kYellow{1.0f, 0.85f, 0.35f}, kRed{1.0f, 0.42f, 0.42f}, kCyan{0.5f, 0.85f, 1.0f},
            kGray{0.62f}, kDark{0.07f, 0.07f, 0.09f}, kAccent{0.25f, 0.45f, 0.8f};
        const std::array<const char *, 5> kLevelNames{"Output", "Warnings", "Errors", "Network", "System"};

        glm::vec3 colorFor(const LogLevel level) {
            switch (level) {
                case LogLevel::Warning: return kYellow;
                case LogLevel::Error: return kRed;
                case LogLevel::Network: return kCyan;
                case LogLevel::System: return kGray;
                default: return kWhite;
            }
        }

        template<class T> T *add(Instance &parent, std::string name) {
            auto child = std::make_unique<T>(std::move(name));
            T *raw = child.get();
            parent.addChild(std::move(child));
            return raw;
        }
        void style(GuiObject &o, const glm::vec3 background, const double transparency) {
            o.setInlineStyle(StyleProp::BackgroundColor3, background);
            o.setInlineStyle(StyleProp::BackgroundTransparency, transparency);
        }
        void label(GuiObject &o, const glm::vec3 color, const double size) {
            o.setInlineStyle(StyleProp::TextColor3, color);
            o.setInlineStyle(StyleProp::TextSize, size);
            o.setInlineStyle(StyleProp::BackgroundTransparency, 1.0);
        }
        void place(GuiObject &o, const ui::UDim2 position, const ui::UDim2 size) {
            o.setPosition(position);
            o.setSize(size);
        }
    }

    std::span<const ShellUiInfo> shellUiInfos() { return kInfos; }
    const ShellUiInfo *findShellUi(const std::string_view name) {
        for (const ShellUiInfo &info : kInfos) if (info.name == name) return &info;
        return nullptr;
    }

    ShellService::ShellService(UiService &ui, DebugLog &log, NetworkService *network)
        : Service{"ShellService"}, ui_{ui}, log_{log}, network_{network} {
        root_ = std::make_unique<Instance>();
        enabledBits_.store((1u << static_cast<unsigned>(ShellUi::Count)) - 1u);
        buildPanel();
        buildNotice();
        buildLoading();
        ui_.addExternalRoot(*root_);
    }

    ShellService::~ShellService() { ui_.removeExternalRoot(*root_); }

    bool ShellService::isForced(const ShellUi which) const {
        for (const ShellUiInfo &info : kInfos) if (info.id == which) return info.forced;
        return false;
    }

    bool ShellService::setEnabled(const ShellUi which, const bool enabled) {
        if (isForced(which) && !enabled) return false;
        const std::uint32_t bit = 1u << static_cast<unsigned>(which);
        if (enabled) enabledBits_.fetch_or(bit, std::memory_order_acq_rel);
        else enabledBits_.fetch_and(~bit, std::memory_order_acq_rel);
        if (!enabled && which == ShellUi::KickNotice && noticeGui_) noticeGui_->setEnabled(false);
        if (!enabled && which == ShellUi::ErrorNotice && toastGui_) toastGui_->setEnabled(false);
        return true;
    }

    // ---- debug panel ------------------------------------------------------------------
    void ShellService::buildPanel() {
        panelGui_ = add<ScreenGui>(*root_, "DebugPanel");
        panelGui_->setDisplayOrder(1'000'000);
        panelGui_->setEnabled(false);
        panel_ = add<Frame>(*panelGui_, "Panel");
        place(*panel_, ui::UDim2::fromOffset(0, 0), {{1.0f, 0.0f}, {0.5f, 0.0f}});
        style(*panel_, kDark, 0.12);
        panel_->setActive(true);   // the panel takes the mouse while it is open
        static constexpr std::array<const char *, 3> tabs{"Output", "Network", "Info"};
        for (int i = 0; i < 3; ++i) {
            auto *button = add<TextButton>(*panel_, std::string{"Tab"} + tabs[static_cast<std::size_t>(i)]);
            place(*button, ui::UDim2::fromOffset(6.0f + 78.0f * static_cast<float>(i), 3.0f), ui::UDim2::fromOffset(74.0f, 20.0f));
            button->setText(tabs[static_cast<std::size_t>(i)]);
            label(*button, kWhite, 13);
            button->setInlineStyle(StyleProp::BackgroundTransparency, 0.0);
            tabButtons_[static_cast<std::size_t>(i)] = button;
            button->MouseButton1Click.connect([this, i] { tab_ = i; dirty_ = true; });
        }
        for (std::size_t i = 0; i < filterButtons_.size(); ++i) {
            auto *button = add<TextButton>(*panel_, std::string{"Filter"} + kLevelNames[i]);
            place(*button, {{1.0f, -396.0f + 76.0f * static_cast<float>(i)}, {0.0f, 3.0f}}, ui::UDim2::fromOffset(72.0f, 20.0f));
            button->setText(kLevelNames[i]);
            label(*button, colorFor(static_cast<LogLevel>(i)), 12);
            button->setInlineStyle(StyleProp::BackgroundTransparency, 0.0);
            filterButtons_[i] = button;
            button->MouseButton1Click.connect([this, i] { show_[i] = !show_[i]; dirty_ = true; });
        }
        for (std::size_t i = 0; i < 64; ++i) {
            auto *row = add<TextLabel>(*panel_, "Row");
            place(*row, ui::UDim2::fromOffset(8.0f, kHeader + 4.0f + kRowHeight * static_cast<float>(i)), {{1.0f, -16.0f}, {0.0f, kRowHeight}});
            label(*row, kWhite, 12);
            row->setTextXAlignment(ui::TextXAlignment::Left);
            row->setTextTruncate(ui::TextTruncate::AtEnd);
            row->setVisible(false);
            rows_.push_back(row);
        }
        body_ = add<TextLabel>(*panel_, "Body");
        place(*body_, ui::UDim2::fromOffset(8.0f, kHeader + 6.0f), {{1.0f, -16.0f}, {1.0f, -(kHeader + 10.0f)}});
        label(*body_, kWhite, 13);
        body_->setTextXAlignment(ui::TextXAlignment::Left);
        body_->setTextYAlignment(ui::TextYAlignment::Top);
        body_->setVisible(false);
    }

    std::string ShellService::formatEntry(const LogEntry &entry) {
        char stamp[24];
        std::snprintf(stamp, sizeof stamp, "%7.2f  ", entry.time);
        const char *tag = entry.level == LogLevel::Warning ? "[warn] " : entry.level == LogLevel::Error ? "[error] "
                          : entry.level == LogLevel::Network ? "[net] " : entry.level == LogLevel::System ? "[sys] " : "";
        std::string line = stamp;
        line += tag;
        for (const char c : entry.text) line.push_back(c == '\n' || c == '\t' ? ' ' : c);
        return line;
    }

    void ShellService::toggleDebugPanel() {
        panelOpen_ = !panelOpen_;
        panelGui_->setEnabled(panelOpen_);
        dirty_ = true;
    }

    void ShellService::refreshPanel(const float deltaSeconds, const UiInputFrame &input) {
        if (deltaSeconds > 0) fps_ = fps_ * 0.9f + (1.0f / deltaSeconds) * 0.1f;
        for (auto &entry : log_.since(shownUpTo_)) { shownUpTo_ = entry.id; all_.push_back(std::move(entry)); dirty_ = true; }
        if (all_.size() > DebugLog::kCapacity) all_.erase(all_.begin(), all_.begin() + static_cast<std::ptrdiff_t>(all_.size() - DebugLog::kCapacity));
        const float surfaceHeight = ui_.surfaceSize().y;
        const auto visible = static_cast<std::size_t>(std::clamp((surfaceHeight * 0.5f - kHeader - 10.0f) / kRowHeight, 1.0f, 64.0f));
        // The wheel scrolls the log while the pointer is over the panel.
        if (input.pointerPresent && input.pointer.y < surfaceHeight * 0.5f && input.scroll.y != 0.0f) {
            const auto step = static_cast<std::size_t>(std::max(1.0f, std::abs(input.scroll.y) * 3.0f));
            if (input.scroll.y > 0) scroll_ += step; else scroll_ = scroll_ > step ? scroll_ - step : 0;
            dirty_ = true;
        }
        for (std::size_t i = 0; i < tabButtons_.size(); ++i)
            tabButtons_[i]->setInlineStyle(StyleProp::BackgroundColor3, static_cast<int>(i) == tab_ ? kAccent : glm::vec3{0.18f, 0.18f, 0.22f});
        for (std::size_t i = 0; i < filterButtons_.size(); ++i) {
            filterButtons_[i]->setVisible(tab_ == 0);
            filterButtons_[i]->setInlineStyle(StyleProp::BackgroundColor3, show_[i] ? glm::vec3{0.2f, 0.2f, 0.26f} : glm::vec3{0.08f, 0.08f, 0.1f});
        }
        if (tab_ == 0) {
            body_->setVisible(false);
            if (!dirty_) return;
            dirty_ = false;
            std::vector<const LogEntry *> shown;
            for (const LogEntry &e : all_) if (show_[static_cast<std::size_t>(e.level)]) shown.push_back(&e);
            scroll_ = std::min(scroll_, shown.size() > visible ? shown.size() - visible : 0);
            const std::size_t end = shown.size() - scroll_;
            const std::size_t begin = end > visible ? end - visible : 0;
            for (std::size_t r = 0; r < rows_.size(); ++r) {
                const bool used = r < visible && begin + r < end;
                rows_[r]->setVisible(used);
                if (!used) continue;
                const LogEntry &e = *shown[begin + r];
                rows_[r]->setText(formatEntry(e));
                rows_[r]->setInlineStyle(StyleProp::TextColor3, colorFor(e.level));
            }
            return;
        }
        for (TextLabel *row : rows_) row->setVisible(false);
        body_->setVisible(true);
        if (clock_ < nextBody_ && !dirty_) return;
        nextBody_ = clock_ + 0.25;
        dirty_ = false;
        std::string text;
        if (tab_ == 1) {
            text = network_ ? network_->describe() : "No network service.";
        } else {
            char line[224];
            std::snprintf(line, sizeof line, "%.0f fps   %.2f ms/frame\nWindow %.0f x %.0f pt   UI scale %.2fx\nOutput %.0f x %.0f px   Scene %u x %u px\nLog lines retained %zu\n",
                          fps_, fps_ > 0 ? 1000.0f / fps_ : 0.0f, ui_.surfaceSize().x, ui_.surfaceSize().y, ui_.contentScale(),
                          ui_.surfaceSize().x * ui_.contentScale(), ui_.surfaceSize().y * ui_.contentScale(),
                          sceneWidth_, sceneHeight_, all_.size());
            text = line;
            text += "\nF9 closes this panel. The Output tab filters by level; the wheel scrolls.";
        }
        body_->setText(text);
    }

    // ---- notices ------------------------------------------------------------------------
    void ShellService::buildNotice() {
        noticeGui_ = add<ScreenGui>(*root_, "KickNotice");
        noticeGui_->setDisplayOrder(900'000);
        noticeGui_->setEnabled(false);
        auto *dim = add<Frame>(*noticeGui_, "Dim");
        place(*dim, ui::UDim2::fromOffset(0, 0), ui::UDim2::fromScale(1, 1));
        style(*dim, {0, 0, 0}, 0.45);
        dim->setActive(true);   // blocks the game behind it
        auto *card = add<Frame>(*dim, "Card");
        card->setAnchorPoint({0.5f, 0.5f});
        place(*card, ui::UDim2::fromScale(0.5f, 0.5f), ui::UDim2::fromOffset(460.0f, 190.0f));
        style(*card, kDark, 0.0);
        card->setActive(true);
        noticeTitle_ = add<TextLabel>(*card, "Title");
        place(*noticeTitle_, ui::UDim2::fromOffset(20.0f, 16.0f), {{1.0f, -40.0f}, {0.0f, 28.0f}});
        label(*noticeTitle_, kRed, 20);
        noticeTitle_->setTextXAlignment(ui::TextXAlignment::Left);
        noticeText_ = add<TextLabel>(*card, "Message");
        place(*noticeText_, ui::UDim2::fromOffset(20.0f, 54.0f), {{1.0f, -40.0f}, {0.0f, 78.0f}});
        label(*noticeText_, kWhite, 15);
        noticeText_->setTextXAlignment(ui::TextXAlignment::Left);
        noticeText_->setTextYAlignment(ui::TextYAlignment::Top);
        noticeText_->setTextWrapped(true);
        auto *quit = add<TextButton>(*card, "Quit");
        place(*quit, {{1.0f, -120.0f}, {1.0f, -46.0f}}, ui::UDim2::fromOffset(100.0f, 32.0f));
        quit->setText("Quit game");
        label(*quit, kWhite, 15);
        quit->setInlineStyle(StyleProp::BackgroundColor3, kAccent);
        quit->setInlineStyle(StyleProp::BackgroundTransparency, 0.0);
        quit->MouseButton1Click.connect([this] { if (quit_) quit_(); });

        toastGui_ = add<ScreenGui>(*root_, "ErrorNotice");
        toastGui_->setDisplayOrder(800'000);
        toastGui_->setEnabled(false);
        auto *toast = add<Frame>(*toastGui_, "Toast");
        // Bottom right: the debug panel owns the top half of the screen, and a toast must never sit under it.
        toast->setAnchorPoint({1.0f, 1.0f});
        place(*toast, {{1.0f, -16.0f}, {1.0f, -16.0f}}, ui::UDim2::fromOffset(380.0f, 64.0f));
        style(*toast, {0.25f, 0.07f, 0.07f}, 0.05);
        toastText_ = add<TextLabel>(*toast, "Text");
        place(*toastText_, ui::UDim2::fromOffset(12.0f, 8.0f), {{1.0f, -24.0f}, {1.0f, -16.0f}});
        label(*toastText_, kWhite, 14);
        toastText_->setTextXAlignment(ui::TextXAlignment::Left);
        toastText_->setTextYAlignment(ui::TextYAlignment::Top);
        toastText_->setTextWrapped(true);
    }

    // ---- loading screen ----------------------------------------------------------------
    void ShellService::buildLoading() {
        loadingGui_ = add<ScreenGui>(*root_, "LoadingScreen");
        loadingGui_->setDisplayOrder(950'000);
        loadingGui_->setEnabled(false);
        auto *back = add<Frame>(*loadingGui_, "Back");
        place(*back, ui::UDim2::fromOffset(0, 0), ui::UDim2::fromScale(1, 1));
        style(*back, kDark, 0.0);
        back->setActive(true);   // the game behind it is not ready to be clicked
        auto *title = add<TextLabel>(*back, "Title");
        title->setAnchorPoint({0.5f, 0.5f});
        place(*title, ui::UDim2::fromScale(0.5f, 0.46f), ui::UDim2::fromOffset(480.0f, 36.0f));
        label(*title, kWhite, 26);
        title->setText("Loading");
        auto *track = add<Frame>(*back, "Track");
        track->setAnchorPoint({0.5f, 0.5f});
        place(*track, ui::UDim2::fromScale(0.5f, 0.52f), ui::UDim2::fromOffset(320.0f, 6.0f));
        style(*track, {0.18f, 0.18f, 0.22f}, 0.0);
        loadingFill_ = add<Frame>(*track, "Fill");
        place(*loadingFill_, ui::UDim2::fromOffset(0, 0), ui::UDim2::fromScale(0.0f, 1.0f));
        style(*loadingFill_, kAccent, 0.0);
        loadingStage_ = add<TextLabel>(*back, "Stage");
        loadingStage_->setAnchorPoint({0.5f, 0.5f});
        place(*loadingStage_, ui::UDim2::fromScale(0.5f, 0.56f), ui::UDim2::fromOffset(480.0f, 22.0f));
        label(*loadingStage_, kGray, 14);
    }

    void ShellService::setLoading(const bool show, const float progress, const std::string &stage) {
        const bool visible = show && isEnabled(ShellUi::LoadingScreen);
        if (loadingGui_->enabled() != visible) loadingGui_->setEnabled(visible);
        if (!visible) return;
        loadingFill_->setSize(ui::UDim2::fromScale(std::clamp(progress, 0.0f, 1.0f), 1.0f));
        if (stage != loadingStageText_) {
            loadingStageText_ = stage;
            loadingStage_->setText(stage);
        }
    }

    void ShellService::showKick(const std::string &title, const std::string &message) {
        if (!isEnabled(ShellUi::KickNotice)) return;
        noticeTitle_->setText(title);
        noticeText_->setText(message);
        noticeGui_->setEnabled(true);
        noticeShown_ = true;
    }

    void ShellService::showError(const std::string &message) {
        if (!isEnabled(ShellUi::ErrorNotice)) return;
        toastText_->setText(message);
        toastGui_->setEnabled(true);
        toastUntil_ = clock_ + 8.0;
    }

    void ShellService::update(const float deltaSeconds, const UiInputFrame &input, const bool toggle) {
        clock_ += deltaSeconds;
        if (toggle) toggleDebugPanel();
        if (toastGui_->enabled() && clock_ > toastUntil_) toastGui_->setEnabled(false);
        if (panelOpen_) refreshPanel(deltaSeconds, input);
    }
}
