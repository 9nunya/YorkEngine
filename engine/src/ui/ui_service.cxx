#include "engine/ui/ui_service.hxx"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "assets/image_decode.hxx"
#include "engine/core/world/world.hxx"
#include "engine/ui/style_sheet.hxx"

namespace york::engine {
    namespace {
        // Pixels one wheel notch scrolls.
        constexpr float kWheelStep = 48.0f;
        // A press that moves further than this starts a drag scroll and stops being a click.
        constexpr float kDragThreshold = 4.0f;

        [[nodiscard]] GuiObject *asGui(Instance *instance) {
            return dynamic_cast<GuiObject *>(instance);
        }

        [[nodiscard]] GuiInput mouseInput(const std::size_t button, const glm::vec2 position) {
            GuiInput input;
            input.type = static_cast<GuiInput::Type>(button);
            input.key = static_cast<input::KeyCode>(static_cast<int>(input::KeyCode::MouseButton1) + static_cast<int>(button));
            input.position = position;
            return input;
        }
    }

    UiService::UiService(World &world) : Service{"UiService"}, world_{world} {
        // Any change to the tree invalidates the object lists kept from the last layout.
        addedConnection_ = world.DescendantAdded.connect([this](Instance *, Instance *descendant) {
            layoutStale_ = true;
            if (dynamic_cast<ScreenGui *>(descendant) != nullptr) worldScreensStale_ = true;
        });
        removingConnection_ = world.DescendantRemoving.connect([this](Instance *, Instance *descendant) {
            layoutStale_ = true;
            if (dynamic_cast<ScreenGui *>(descendant) != nullptr) worldScreensStale_ = true;
        });
    }

    UiService::~UiService() {
        addedConnection_.disconnect();
        removingConnection_.disconnect();
        for (auto &[object, connection] : watches_)
            connection.disconnect();
    }

    void UiService::setAssetProvider(AssetBytes provider) {
        assets_ = provider;
        fonts_.setAssetProvider(std::move(provider));
        images_.clear();
    }

    void UiService::setSurface(const glm::vec2 size, const float contentScale) {
        if (!std::isfinite(size.x) || !std::isfinite(size.y) || size.x < 0.0f || size.y < 0.0f ||
            !std::isfinite(contentScale) || contentScale <= 0.0f)
            throw std::invalid_argument("the UI surface needs a finite size and a positive content scale");
        surfaceSize_ = size;
        contentScale_ = contentScale;
    }

    // ---- layout ------------------------------------------------------------------------

    void UiService::addExternalRoot(Instance &root) { externalRoots_.push_back(&root); layoutStale_ = true; }
    void UiService::removeExternalRoot(Instance &root) { std::erase(externalRoots_, &root); layoutStale_ = true; }

    void UiService::collectScreens() {
        // While only the engine's own screens show, another thread may be building the
        // World: do not even look at it. What it adds stays marked for the first look after.
        const bool externalOnly = externalOnly_.load(std::memory_order_acquire);
        if (!externalOnly && worldScreensStale_.exchange(false)) {
            worldScreens_.clear();
            for (Instance *instance : world_.descendants())
                if (auto *screen = dynamic_cast<ScreenGui *>(instance))
                    worldScreens_.push_back(screen);
        }
        std::vector<ScreenGui *> found;
        if (!externalOnly)
            for (ScreenGui *screen : worldScreens_)
                if (screen->enabled())
                    found.push_back(screen);
        // The game's screens by DisplayOrder, then the engine's own on top of them.
        std::stable_sort(found.begin(), found.end(), [](const ScreenGui *a, const ScreenGui *b) {
            return a->displayOrder() < b->displayOrder();
        });
        std::vector<ScreenGui *> shell;
        for (Instance *root : externalRoots_)
            for (Instance *instance : root->descendants())
                if (auto *screen = dynamic_cast<ScreenGui *>(instance); screen != nullptr && screen->enabled())
                    shell.push_back(screen);
        std::stable_sort(shell.begin(), shell.end(), [](const ScreenGui *a, const ScreenGui *b) {
            return a->displayOrder() < b->displayOrder();
        });
        found.insert(found.end(), shell.begin(), shell.end());
        screens_.clear();
        for (ScreenGui *screen : found)
            screens_.push_back({screen, {}});
    }

    void UiService::loadStyleAssets(Screen &screen) {
        for (Instance *instance : screen.gui->descendants()) {
            auto *sheet = dynamic_cast<StyleSheet *>(instance);
            if (sheet == nullptr || sheet->asset().empty() || sheet->assetLoaded())
                continue;
            // A missing asset still counts as loaded, so it is not looked up every frame.
            const auto text = assets_ ? assets_(sheet->asset()) : std::nullopt;
            sheet->loadAsset(text ? *text : std::string{});
        }
    }

    void UiService::relayout(const float deltaSeconds) {
        layoutStale_ = false;
        collectScreens();
        for (Screen &screen : screens_) {
            loadStyleAssets(screen);
            ui::resolveStyles(*screen.gui, deltaSeconds);
            screen.entries = ui::layoutScreen(*screen.gui, ui::Rect{{0.0f, 0.0f}, surfaceSize_}, fonts_);
        }
    }

    void UiService::layout() {
        relayout(0.0f);
    }

    GuiObject *UiService::hitTestEntries(const glm::vec2 point) const {
        for (auto screen = screens_.rbegin(); screen != screens_.rend(); ++screen) {
            for (auto entry = screen->entries.rbegin(); entry != screen->entries.rend(); ++entry) {
                GuiObject *object = entry->object;
                if (!object->active() || !object->interactable())
                    continue;
                if (!object->absoluteRect().intersect(entry->clip).contains(point))
                    continue;
                // Scroll bars sit above the frame's content, so a pointer on one
                // belongs to the frame whatever lies beneath it.
                for (Instance *ancestor = object; ancestor != nullptr; ancestor = ancestor->parent()) {
                    auto *frame = asGui(ancestor);
                    if (frame == nullptr || !frame->isScrolling())
                        continue;
                    const ui::ScrollBarGeometry bars = ui::scrollBars(*frame);
                    if ((bars.verticalTrack && bars.verticalTrack->contains(point)) ||
                        (bars.horizontalTrack && bars.horizontalTrack->contains(point)))
                        return frame;
                }
                return object;
            }
        }
        return nullptr;
    }

    GuiObject *UiService::hitTest(const glm::vec2 point) {
        if (layoutStale_)
            relayout(0.0f);
        return hitTestEntries(point);
    }

    GuiObject *UiService::pickForEditing(const glm::vec2 point) {
        if (layoutStale_)
            relayout(0.0f);
        for (auto screen = screens_.rbegin(); screen != screens_.rend(); ++screen)
            for (auto entry = screen->entries.rbegin(); entry != screen->entries.rend(); ++entry)
                if (entry->object->absoluteRect().intersect(entry->clip).contains(point))
                    return entry->object;
        return nullptr;
    }

    bool UiService::isDrawnForEditing(const GuiObject &object) {
        if (layoutStale_)
            relayout(0.0f);
        for (const Screen &screen : screens_)
            for (const auto &entry : screen.entries)
                if (entry.object == &object)
                    return true;
        return false;
    }

    // ---- watching objects the service points at ------------------------------------------

    void UiService::watch(GuiObject &object) {
        if (watches_.contains(&object))
            return;
        GuiObject *raw = &object;
        watches_.emplace(raw, object.Destroying.connect([this, raw](Instance *) { forget(raw); }));
    }

    void UiService::forget(GuiObject *object) {
        if (const auto found = watches_.find(object); found != watches_.end()) {
            found->second.disconnect();
            watches_.erase(found);
        }
        std::erase(hoverChain_, object);
        if (hoverTarget_ == object) hoverTarget_ = nullptr;
        if (focused_ == object) focused_ = nullptr;
        for (GuiObject *&pressed : pressTarget_)
            if (pressed == object) pressed = nullptr;
        if (drag_.frame == object) drag_ = {};
    }

    void UiService::setPressedChain(GuiObject &object, const bool pressed) {
        for (Instance *instance = &object; instance != nullptr; instance = instance->parent())
            if (auto *gui = asGui(instance))
                gui->setPressed(pressed);
    }

    bool UiService::sinksPointer() const noexcept {
        if (std::ranges::any_of(gameOwned_, [](const bool owned) { return owned; }))
            return false;
        return hoverTarget_ != nullptr ||
               std::ranges::any_of(pressTarget_, [](const GuiObject *target) { return target != nullptr; });
    }

    // ---- input -----------------------------------------------------------------------------

    void UiService::update(const float deltaSeconds, const UiInputFrame &input) {
        time_ += static_cast<double>(deltaSeconds);
        relayout(deltaSeconds);
        routePointer(input);
        routeWheel(input);
        routeText(input);
        lastPointer_ = input.pointer;

        // Stop watching objects nothing points at any more.
        std::vector<GuiObject *> unused;
        for (const auto &[object, connection] : watches_) {
            const bool used = std::ranges::find(hoverChain_, object) != hoverChain_.end() || object == focused_ ||
                              object == drag_.frame ||
                              std::ranges::find(pressTarget_, object) != pressTarget_.end();
            if (!used)
                unused.push_back(object);
        }
        for (GuiObject *object : unused)
            forget(object);
    }

    void UiService::updateHover(GuiObject *target, const UiInputFrame &input) {
        std::vector<GuiObject *> chain;
        for (Instance *instance = target; instance != nullptr; instance = instance->parent()) {
            if (auto *gui = asGui(instance))
                chain.push_back(gui);
            else
                break;
        }
        const std::vector<GuiObject *> previous = hoverChain_;
        const glm::vec2 point = input.pointer;
        // Watched before any event fires: a listener may destroy any of them.
        for (GuiObject *object : chain)
            watch(*object);

        for (GuiObject *object : previous) {
            if (std::ranges::find(chain, object) != chain.end() || !live(object))
                continue;
            object->setHovered(false);
            fire(object, &GuiObject::MouseLeave, point.x, point.y);
        }
        // Outermost first, like a pointer crossing each boundary in turn.
        for (auto object = chain.rbegin(); object != chain.rend(); ++object) {
            if (std::ranges::find(previous, *object) != previous.end() || !live(*object))
                continue;
            (*object)->setHovered(true);
            fire(*object, &GuiObject::MouseEnter, point.x, point.y);
        }
        std::erase_if(chain, [this](const GuiObject *object) { return !live(object); });
        hoverChain_ = chain;
        hoverTarget_ = !chain.empty() && chain.front() == target ? target : nullptr;

        if (input.pointerPresent && input.pointer != lastPointer_) {
            GuiInput moved;
            moved.type = GuiInput::Type::MouseMovement;
            moved.position = point;
            for (GuiObject *object : std::vector<GuiObject *>{hoverChain_}) {
                fire(object, &GuiObject::MouseMoved, point.x, point.y);
                fire(object, &GuiObject::InputChanged, moved);
            }
        }
    }

    void UiService::routePointer(const UiInputFrame &input) {
        const bool present = input.pointerPresent && surfaceSize_.x > 0.0f && surfaceSize_.y > 0.0f;
        GuiObject *target = present ? hitTestEntries(input.pointer) : nullptr;
        updateHover(target, input);
        if (!live(target))
            target = nullptr;

        for (std::size_t button = 0; button < 3; ++button) {
            // A pointer the UI lost (cursor locked) counts as a release.
            const bool down = present && input.buttons[button];
            if (down && !previousButtons_[button])
                press(button, target, input.pointer);
            else if (!down && previousButtons_[button])
                releaseButton(button, target, input.pointer);
            previousButtons_[button] = down;
        }
        if (drag_.frame != nullptr && present && input.buttons[0])
            dragScroll(input.pointer);
    }

    void UiService::press(const std::size_t button, GuiObject *target, const glm::vec2 pointer) {
        if (target == nullptr) {
            // A press that starts on the game belongs to the game until released,
            // even if the pointer later crosses the UI.
            gameOwned_[button] = true;
            if (button == 0 && live(focused_))
                release(*focused_, false);
            return;
        }
        watch(*target);
        pressTarget_[button] = target;
        if (button == 0)
            setPressedChain(*target, true);
        if (button == 0) fire(target, &GuiObject::MouseButton1Down, pointer.x, pointer.y);
        else if (button == 1) fire(target, &GuiObject::MouseButton2Down, pointer.x, pointer.y);
        fire(target, &GuiObject::InputBegan, mouseInput(button, pointer));
        if (button != 0 || !live(target))
            return;

        if (target->kind() == GuiObject::Kind::TextBox)
            focus(*target);
        else if (live(focused_))
            release(*focused_, false);
        if (!live(target))
            return;

        GuiObject *frame = nullptr;
        for (Instance *instance = target; instance != nullptr; instance = instance->parent())
            if (auto *gui = asGui(instance); gui != nullptr && gui->isScrolling() && gui->scrollingEnabled()) {
                frame = gui;
                break;
            }
        if (frame == nullptr)
            return;
        watch(*frame);
        if (!beginBarDrag(*frame, pointer) && target->kind() != GuiObject::Kind::TextBox)
            drag_ = {frame, ScrollDrag::Mode::Content, pointer, frame->canvasPosition(), 0.0f, false};
    }

    void UiService::releaseButton(const std::size_t button, GuiObject *target, const glm::vec2 pointer) {
        GuiObject *pressed = pressTarget_[button];
        pressTarget_[button] = nullptr;
        gameOwned_[button] = false;
        const bool dragged = button == 0 && drag_.frame != nullptr && drag_.moved;
        if (button == 0)
            drag_ = {};
        if (!live(pressed))
            return;
        if (button == 0) {
            setPressedChain(*pressed, false);
            fire(pressed, &GuiObject::MouseButton1Up, pointer.x, pointer.y);
        } else if (button == 1) {
            fire(pressed, &GuiObject::MouseButton2Up, pointer.x, pointer.y);
        }
        fire(pressed, &GuiObject::InputEnded, mouseInput(button, pointer));
        if (dragged || target != pressed || !live(pressed))
            return;
        if (button == 0) {
            fire(pressed, &GuiObject::MouseButton1Click);
            if (live(pressed) && pressed->isButton() && pressed->interactable())
                fire(pressed, &GuiObject::Activated);
        } else if (button == 1) {
            fire(pressed, &GuiObject::MouseButton2Click);
        }
    }

    bool UiService::beginBarDrag(GuiObject &frame, const glm::vec2 pointer) {
        const ui::ScrollBarGeometry bars = ui::scrollBars(frame);
        const glm::vec2 maximum = frame.maxCanvasPosition();
        const auto begin = [&](const ScrollDrag::Mode mode, const ui::Rect &track, const ui::Rect &thumb,
                               const bool vertical) {
            float grab = vertical ? pointer.y - thumb.min.y : pointer.x - thumb.min.x;
            drag_ = {&frame, mode, pointer, frame.canvasPosition(), grab, true};
            if (!thumb.contains(pointer)) {
                // Clicking the track jumps the thumb under the pointer.
                grab = (vertical ? thumb.size().y : thumb.size().x) * 0.5f;
                drag_.grab = grab;
                dragScroll(pointer);
            }
            (void)track;
            return true;
        };
        if (bars.verticalTrack && bars.verticalThumb && maximum.y > 0.0f && bars.verticalTrack->contains(pointer))
            return begin(ScrollDrag::Mode::VerticalBar, *bars.verticalTrack, *bars.verticalThumb, true);
        if (bars.horizontalTrack && bars.horizontalThumb && maximum.x > 0.0f && bars.horizontalTrack->contains(pointer))
            return begin(ScrollDrag::Mode::HorizontalBar, *bars.horizontalTrack, *bars.horizontalThumb, false);
        return false;
    }

    void UiService::dragScroll(const glm::vec2 pointer) {
        if (!live(drag_.frame)) {
            drag_ = {};
            return;
        }
        GuiObject &frame = *drag_.frame;
        if (drag_.mode == ScrollDrag::Mode::Content) {
            const glm::vec2 delta = pointer - drag_.startPointer;
            if (!drag_.moved && glm::length(delta) < kDragThreshold)
                return;
            drag_.moved = true;
            frame.setCanvasPosition(drag_.startCanvas - delta);
            return;
        }
        const ui::ScrollBarGeometry bars = ui::scrollBars(frame);
        const glm::vec2 maximum = frame.maxCanvasPosition();
        glm::vec2 position = frame.canvasPosition();
        if (drag_.mode == ScrollDrag::Mode::VerticalBar && bars.verticalTrack && bars.verticalThumb) {
            const float room = bars.verticalTrack->size().y - bars.verticalThumb->size().y;
            if (room > 0.0f)
                position.y = std::clamp((pointer.y - drag_.grab - bars.verticalTrack->min.y) / room, 0.0f, 1.0f) *
                             maximum.y;
        } else if (drag_.mode == ScrollDrag::Mode::HorizontalBar && bars.horizontalTrack && bars.horizontalThumb) {
            const float room = bars.horizontalTrack->size().x - bars.horizontalThumb->size().x;
            if (room > 0.0f)
                position.x = std::clamp((pointer.x - drag_.grab - bars.horizontalTrack->min.x) / room, 0.0f, 1.0f) *
                             maximum.x;
        }
        drag_.moved = true;
        frame.setCanvasPosition(position);
    }

    void UiService::routeWheel(const UiInputFrame &input) {
        unusedScroll_ = input.scroll;
        if (input.scroll == glm::vec2{0.0f} || hoverTarget_ == nullptr)
            return;
        // The pointer is over the UI, which takes the wheel whether or not it can use it.
        unusedScroll_ = {};
        for (GuiObject *object : std::vector<GuiObject *>{hoverChain_}) {
            if (!live(object) || !object->isScrolling() || !object->scrollingEnabled())
                continue;
            const glm::vec2 maximum = object->maxCanvasPosition();
            const bool vertical = maximum.y > 0.0f && input.scroll.y != 0.0f;
            const bool horizontal = maximum.x > 0.0f && input.scroll.x != 0.0f;
            if (!vertical && !horizontal)
                continue;
            glm::vec2 position = object->canvasPosition();
            if (vertical) position.y -= input.scroll.y * kWheelStep;
            if (horizontal) position.x -= input.scroll.x * kWheelStep;
            object->setCanvasPosition(position);
            break;
        }
        GuiInput wheel;
        wheel.type = GuiInput::Type::MouseWheel;
        wheel.position = input.pointer;
        wheel.wheel = input.scroll.y;
        fire(hoverTarget_, &GuiObject::InputChanged, wheel);
    }

    void UiService::routeText(const UiInputFrame &input) {
        if (!live(focused_))
            return;
        GuiObject &box = *focused_;
        std::vector<char32_t> codepoints = ui::decodeUtf8(box.text());
        std::size_t caret = std::min(box.caret(), codepoints.size());
        bool changed = false;

        for (const char32_t typed : input.text) {
            if (typed < 0x20 || typed == 0x7f)
                continue;
            codepoints.insert(codepoints.begin() + static_cast<std::ptrdiff_t>(caret), typed);
            ++caret;
            changed = true;
        }
        for (const input::KeyCode key : input.editKeys) {
            switch (key) {
                case input::KeyCode::Backspace:
                    if (caret > 0) {
                        codepoints.erase(codepoints.begin() + static_cast<std::ptrdiff_t>(caret) - 1);
                        --caret;
                        changed = true;
                    }
                    break;
                case input::KeyCode::Delete:
                    if (caret < codepoints.size()) {
                        codepoints.erase(codepoints.begin() + static_cast<std::ptrdiff_t>(caret));
                        changed = true;
                    }
                    break;
                case input::KeyCode::Left: caret = caret > 0 ? caret - 1 : 0; break;
                case input::KeyCode::Right: caret = std::min(caret + 1, codepoints.size()); break;
                case input::KeyCode::Home: caret = 0; break;
                case input::KeyCode::End: caret = codepoints.size(); break;
                case input::KeyCode::Return:
                case input::KeyCode::KeypadEnter:
                    if (changed) box.setText(ui::encodeUtf8(std::u32string{codepoints.begin(), codepoints.end()}));
                    release(box, true);
                    return;
                case input::KeyCode::Escape:
                    if (changed) box.setText(ui::encodeUtf8(std::u32string{codepoints.begin(), codepoints.end()}));
                    release(box, false);
                    return;
                default:
                    break;
            }
        }
        if (changed)
            box.setText(ui::encodeUtf8(std::u32string{codepoints.begin(), codepoints.end()}));
        if (live(&box))
            box.setCaret(caret);
    }

    void UiService::focus(GuiObject &textBox) {
        if (textBox.kind() != GuiObject::Kind::TextBox)
            throw std::invalid_argument("only a TextBox can take focus");
        if (focused_ == &textBox)
            return;
        if (focused_ != nullptr)
            release(*focused_, false);
        watch(textBox);
        focused_ = &textBox;
        textBox.setFocused(true);
        if (textBox.clearTextOnFocus())
            textBox.setText({});
        if (!live(&textBox))
            return;
        textBox.setCaret(ui::decodeUtf8(textBox.text()).size());
        fire(&textBox, &GuiObject::Focused);
    }

    void UiService::release(GuiObject &textBox, const bool submitted) {
        if (focused_ != &textBox)
            return;
        focused_ = nullptr;
        textBox.setFocused(false);
        textBox.FocusLost.fire(submitted);
    }

    // ---- drawing -----------------------------------------------------------------------------

    std::optional<ui::ImageInfo> UiService::imageFor(const std::string_view assetId) {
        auto found = images_.find(assetId);
        if (found == images_.end()) {
            ImageSlot slot;
            const auto keep = [&](types::ImageData &&decoded) {
                slot.texture = nextImageTexture_++;
                slot.width = static_cast<int>(decoded.width);
                slot.height = static_cast<int>(decoded.height);
                slot.pixels = std::move(decoded.rgbaPixels);
            };
            if (const auto ready = decoded_ ? decoded_(assetId) : nullptr) {
                keep(std::move(*ready));
            } else if (assets_) {
                if (const auto bytes = assets_(assetId)) {
                    try {
                        keep(assets::decodeImage(
                            std::string{assetId}, {}, std::vector<std::uint8_t>{bytes->begin(), bytes->end()}));
                    } catch (const std::exception &) {
                        // An undecodable image draws nothing; the failure is cached below.
                    }
                }
            }
            found = images_.emplace(std::string{assetId}, std::move(slot)).first;
        }
        if (found->second.texture == 0)
            return std::nullopt;
        return ui::ImageInfo{found->second.texture, found->second.width, found->second.height};
    }

    const types::UiDrawData &UiService::buildDrawData() {
        if (layoutStale_)
            relayout(0.0f);
        draw_ = {};
        draw_.surfaceSize = surfaceSize_;
        draw_.scale = contentScale_;

        const ui::PaintContext context{
            fonts_, atlas_,
            [this](const std::string_view assetId) { return imageFor(assetId); },
            time_,
        };
        for (const Screen &screen : screens_)
            ui::paintObjects(screen.entries, context, draw_);

        // Textures the renderer has not seen: changed glyph pages and new images.
        const auto &pages = atlas_.pages();
        builtAtlasVersions_.resize(pages.size());
        submittedAtlasVersions_.resize(pages.size());
        for (std::size_t i = 0; i < pages.size(); ++i) {
            builtAtlasVersions_[i] = pages[i].version;
            if (pages[i].version == submittedAtlasVersions_[i])
                continue;
            types::UiTextureUpload upload;
            upload.id = ui::kAtlasTextureBase + static_cast<std::uint32_t>(i);
            upload.width = upload.height = ui::GlyphAtlas::kPageSize;
            upload.srgb = false;
            upload.rgbaPixels.resize(pages[i].pixels.size() * 4);
            for (std::size_t texel = 0; texel < pages[i].pixels.size(); ++texel) {
                upload.rgbaPixels[texel * 4 + 0] = 255;
                upload.rgbaPixels[texel * 4 + 1] = 255;
                upload.rgbaPixels[texel * 4 + 2] = 255;
                upload.rgbaPixels[texel * 4 + 3] = pages[i].pixels[texel];
            }
            draw_.uploads.push_back(std::move(upload));
        }
        for (const auto &[assetId, slot] : images_) {
            if (slot.texture == 0 || slot.uploaded)
                continue;
            types::UiTextureUpload upload;
            upload.id = slot.texture;
            upload.width = static_cast<std::uint32_t>(slot.width);
            upload.height = static_cast<std::uint32_t>(slot.height);
            upload.srgb = true;
            upload.rgbaPixels = slot.pixels;
            draw_.uploads.push_back(std::move(upload));
        }
        return draw_;
    }

    void UiService::frameSubmitted() {
        submittedAtlasVersions_ = builtAtlasVersions_;
        for (auto &[assetId, slot] : images_) {
            if (slot.texture == 0)
                continue;
            slot.uploaded = true;
            slot.pixels = {};
        }
    }
}
