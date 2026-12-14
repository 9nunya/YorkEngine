#include "engine/scripting/detail/ui_bridge.hxx"

#include <cmath>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

#include "engine/scripting/detail/value_bridge.hxx"
#include "engine/ui/gui_object.hxx"
#include "engine/ui/ui_service.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine {
    namespace {
        using scripting::detail::dispatchSignal;
        using scripting::detail::invalidateSignal;
        using scripting::detail::pushSignal;
        using scripting::detail::Signal;

        constexpr const char *udimMeta = "York.UDim";
        constexpr const char *udim2Meta = "York.UDim2";

        float checkFinite(lua_State *state, const int index, const char *what) {
            const double value = luaL_checknumber(state, index);
            if (!std::isfinite(value))
                luaL_error(state, "%s must be finite", what);
            return static_cast<float>(value);
        }

        // ---- values -----------------------------------------------------------------

        void pushUDim(lua_State *state, const ui::UDim value) {
            new (lua_newuserdata(state, sizeof(ui::UDim))) ui::UDim{value};
            luaL_getmetatable(state, udimMeta);
            lua_setmetatable(state, -2);
        }

        void pushUDim2(lua_State *state, const ui::UDim2 value) {
            new (lua_newuserdata(state, sizeof(ui::UDim2))) ui::UDim2{value};
            luaL_getmetatable(state, udim2Meta);
            lua_setmetatable(state, -2);
        }

        ui::UDim checkUDim(lua_State *state, const int index) {
            return *static_cast<ui::UDim *>(luaL_checkudata(state, index, udimMeta));
        }

        ui::UDim2 checkUDim2(lua_State *state, const int index) {
            return *static_cast<ui::UDim2 *>(luaL_checkudata(state, index, udim2Meta));
        }

        // Vector2 is a native vector with z = 0.
        glm::vec2 checkVector2(lua_State *state, const int index) {
            const LUA_VECTOR_TYPE *value = luaL_checkvector(state, index);
            if (!std::isfinite(value[0]) || !std::isfinite(value[1]))
                luaL_error(state, "Vector2 must be finite");
            return {value[0], value[1]};
        }

        void pushVector2(lua_State *state, const glm::vec2 value) {
            lua_pushvector(state, value.x, value.y, 0.0f);
        }

        int udimNew(lua_State *state) {
            pushUDim(state, {checkFinite(state, 1, "UDim scale"), checkFinite(state, 2, "UDim offset")});
            return 1;
        }

        int udimIndex(lua_State *state) {
            const ui::UDim value = checkUDim(state, 1);
            const std::string_view key{luaL_checkstring(state, 2)};
            if (key == "Scale") lua_pushnumber(state, value.scale);
            else if (key == "Offset") lua_pushnumber(state, value.offset);
            else luaL_error(state, "unknown UDim property");
            return 1;
        }

        int udimEquals(lua_State *state) {
            lua_pushboolean(state, checkUDim(state, 1) == checkUDim(state, 2));
            return 1;
        }

        int udimToString(lua_State *state) {
            const ui::UDim value = checkUDim(state, 1);
            lua_pushfstring(state, "%g, %g", static_cast<double>(value.scale), static_cast<double>(value.offset));
            return 1;
        }

        int udim2New(lua_State *state) {
            pushUDim2(state, {{checkFinite(state, 1, "UDim2 x scale"), checkFinite(state, 2, "UDim2 x offset")},
                              {checkFinite(state, 3, "UDim2 y scale"), checkFinite(state, 4, "UDim2 y offset")}});
            return 1;
        }

        int udim2FromScale(lua_State *state) {
            pushUDim2(state, ui::UDim2::fromScale(checkFinite(state, 1, "UDim2 x scale"),
                                                  checkFinite(state, 2, "UDim2 y scale")));
            return 1;
        }

        int udim2FromOffset(lua_State *state) {
            pushUDim2(state, ui::UDim2::fromOffset(checkFinite(state, 1, "UDim2 x offset"),
                                                   checkFinite(state, 2, "UDim2 y offset")));
            return 1;
        }

        int udim2Index(lua_State *state) {
            const ui::UDim2 value = checkUDim2(state, 1);
            const std::string_view key{luaL_checkstring(state, 2)};
            if (key == "X") pushUDim(state, value.x);
            else if (key == "Y") pushUDim(state, value.y);
            else luaL_error(state, "unknown UDim2 property");
            return 1;
        }

        int udim2Equals(lua_State *state) {
            lua_pushboolean(state, checkUDim2(state, 1) == checkUDim2(state, 2));
            return 1;
        }

        int udim2ToString(lua_State *state) {
            const ui::UDim2 value = checkUDim2(state, 1);
            lua_pushfstring(state, "{%g, %g}, {%g, %g}", static_cast<double>(value.x.scale),
                            static_cast<double>(value.x.offset), static_cast<double>(value.y.scale),
                            static_cast<double>(value.y.offset));
            return 1;
        }

        int vector2New(lua_State *state) {
            const float x = static_cast<float>(luaL_optnumber(state, 1, 0.0));
            const float y = static_cast<float>(luaL_optnumber(state, 2, 0.0));
            if (!std::isfinite(x) || !std::isfinite(y))
                luaL_error(state, "Vector2 must be finite");
            pushVector2(state, {x, y});
            return 1;
        }

        void installValueType(lua_State *state, const char *metatable, lua_CFunction index, lua_CFunction equals,
                              lua_CFunction toString) {
            luaL_newmetatable(state, metatable);
            lua_pushcfunction(state, index, nullptr);
            lua_setfield(state, -2, "__index");
            lua_pushcfunction(state, equals, nullptr);
            lua_setfield(state, -2, "__eq");
            lua_pushcfunction(state, toString, nullptr);
            lua_setfield(state, -2, "__tostring");
            lua_pushstring(state, "locked");
            lua_setfield(state, -2, "__metatable");
            lua_setreadonly(state, -1, true);
            lua_pop(state, 1);
        }

        // ---- enums as strings ---------------------------------------------------------

        template <typename E>
        void pushEnum(lua_State *state, const E value) {
            const std::string_view name = ui::enumName(value);
            lua_pushlstring(state, name.data(), name.size());
        }

        template <typename E>
        E checkEnum(lua_State *state, const int index) {
            const std::string_view name{luaL_checkstring(state, index)};
            const auto value = ui::enumFromName<E>(name);
            if (!value)
                luaL_error(state, "invalid %s '%s'", std::string{ui::enumInfo<E>().typeName}.c_str(),
                           std::string{name}.c_str());
            return *value;
        }

        // ---- style-backed properties ------------------------------------------------

        // Properties a StyleSheet can also set; assigning one from a script
        // sets the inline value, which always wins over the cascade.
        std::optional<StyleProp> scriptStyleProp(const std::string_view key) {
            if (key == "BackgroundColor3") return StyleProp::BackgroundColor3;
            if (key == "BackgroundTransparency") return StyleProp::BackgroundTransparency;
            if (key == "TextColor3") return StyleProp::TextColor3;
            if (key == "TextTransparency") return StyleProp::TextTransparency;
            if (key == "Font") return StyleProp::Font;
            if (key == "TextSize") return StyleProp::TextSize;
            if (key == "Opacity") return StyleProp::Opacity;
            if (key == "ImageColor3") return StyleProp::ImageColor3;
            if (key == "ImageTransparency") return StyleProp::ImageTransparency;
            return std::nullopt;
        }

        void pushStyle(lua_State *state, const GuiObject &object, const StyleProp prop) {
            switch (stylePropInfo(prop).kind) {
            case StyleKind::Number: lua_pushnumber(state, object.styleNumber(prop)); break;
            case StyleKind::Color: scripting::detail::pushColor(state, object.styleColor(prop)); break;
            case StyleKind::String: {
                const std::string &text = object.styleString(prop);
                lua_pushlstring(state, text.data(), text.size());
                break;
            }
            case StyleKind::UDim: pushUDim(state, object.styleUDim(prop)); break;
            }
        }

        void setStyle(lua_State *state, GuiObject &object, const StyleProp prop, const int index) {
            const StylePropInfo &info = stylePropInfo(prop);
            StyleValue value;
            switch (info.kind) {
            case StyleKind::Number: {
                const float number = checkFinite(state, index, std::string{info.name}.c_str());
                if (prop == StyleProp::TextSize && number < 0.0f)
                    luaL_error(state, "TextSize must not be negative");
                value = static_cast<double>(number);
                break;
            }
            case StyleKind::Color: value = scripting::detail::checkColor(state, index); break;
            case StyleKind::String: value = std::string{luaL_checkstring(state, index)}; break;
            case StyleKind::UDim: value = checkUDim(state, index); break;
            }
            try {
                object.setInlineStyle(prop, std::move(value));
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
        }

        // ---- plain properties ----------------------------------------------------------

        bool pushGuiProperty(lua_State *state, GuiObject &object, const std::string_view key) {
            if (key == "Position") pushUDim2(state, object.position());
            else if (key == "Size") pushUDim2(state, object.size());
            else if (key == "AnchorPoint") pushVector2(state, object.anchorPoint());
            else if (key == "Visible") lua_pushboolean(state, object.visible());
            else if (key == "ZIndex") lua_pushnumber(state, object.zIndex());
            else if (key == "Rotation") lua_pushnumber(state, object.rotation());
            else if (key == "LayoutOrder") lua_pushnumber(state, object.layoutOrder());
            else if (key == "ClipsDescendants") lua_pushboolean(state, object.clipsDescendants());
            else if (key == "Active") lua_pushboolean(state, object.active());
            else if (key == "Interactable") lua_pushboolean(state, object.interactable());
            else if (key == "AutomaticSize") pushEnum(state, object.automaticSize());
            else if (key == "ClassNames") lua_pushlstring(state, object.classNames().data(), object.classNames().size());
            else if (key == "AbsolutePosition") pushVector2(state, object.absolutePosition());
            else if (key == "AbsoluteSize") pushVector2(state, object.absoluteSize());
            else if (key == "Text" && object.hasText()) lua_pushlstring(state, object.text().data(), object.text().size());
            else if (key == "TextWrapped" && object.hasText()) lua_pushboolean(state, object.textWrapped());
            else if (key == "TextScaled" && object.hasText()) lua_pushboolean(state, object.textScaled());
            else if (key == "TextXAlignment" && object.hasText()) pushEnum(state, object.textXAlignment());
            else if (key == "TextYAlignment" && object.hasText()) pushEnum(state, object.textYAlignment());
            else if (key == "TextBounds" && object.hasText()) pushVector2(state, object.textBounds());
            else if (key == "PlaceholderText" && object.kind() == GuiObject::Kind::TextBox)
                lua_pushlstring(state, object.placeholderText().data(), object.placeholderText().size());
            else if (key == "ClearTextOnFocus" && object.kind() == GuiObject::Kind::TextBox)
                lua_pushboolean(state, object.clearTextOnFocus());
            else if (key == "Image" && object.hasImage())
                lua_pushlstring(state, object.image().data(), object.image().size());
            else if (key == "ScaleType" && object.hasImage()) pushEnum(state, object.scaleType());
            else if (key == "CanvasSize" && object.isScrolling()) pushUDim2(state, object.canvasSize());
            else if (key == "CanvasPosition" && object.isScrolling()) pushVector2(state, object.canvasPosition());
            else if (key == "AbsoluteCanvasSize" && object.isScrolling()) pushVector2(state, object.absoluteCanvasSize());
            else if (key == "ScrollingEnabled" && object.isScrolling()) lua_pushboolean(state, object.scrollingEnabled());
            else if (key == "ScrollBarThickness" && object.isScrolling()) lua_pushnumber(state, object.scrollBarThickness());
            else if (const auto prop = scriptStyleProp(key)) pushStyle(state, object, *prop);
            else return false;
            return true;
        }

        bool setGuiProperty(lua_State *state, GuiObject &object, const std::string_view key, const int index) {
            try {
                if (key == "Position") object.setPosition(checkUDim2(state, index));
                else if (key == "Size") object.setSize(checkUDim2(state, index));
                else if (key == "AnchorPoint") object.setAnchorPoint(checkVector2(state, index));
                else if (key == "Visible") object.setVisible(luaL_checkboolean(state, index));
                else if (key == "ZIndex") object.setZIndex(static_cast<int>(checkFinite(state, index, "ZIndex")));
                else if (key == "Rotation") object.setRotation(checkFinite(state, index, "Rotation"));
                else if (key == "LayoutOrder")
                    object.setLayoutOrder(static_cast<int>(checkFinite(state, index, "LayoutOrder")));
                else if (key == "ClipsDescendants") object.setClipsDescendants(luaL_checkboolean(state, index));
                else if (key == "Active") object.setActive(luaL_checkboolean(state, index));
                else if (key == "Interactable") object.setInteractable(luaL_checkboolean(state, index));
                else if (key == "AutomaticSize") object.setAutomaticSize(checkEnum<ui::AutomaticSize>(state, index));
                else if (key == "ClassNames") object.setClassNames(luaL_checkstring(state, index));
                else if (key == "Text" && object.hasText()) {
                    size_t length = 0;
                    const char *text = luaL_checklstring(state, index, &length);
                    object.setText(std::string{text, length});
                } else if (key == "TextWrapped" && object.hasText()) object.setTextWrapped(luaL_checkboolean(state, index));
                else if (key == "TextScaled" && object.hasText()) object.setTextScaled(luaL_checkboolean(state, index));
                else if (key == "TextXAlignment" && object.hasText())
                    object.setTextXAlignment(checkEnum<ui::TextXAlignment>(state, index));
                else if (key == "TextYAlignment" && object.hasText())
                    object.setTextYAlignment(checkEnum<ui::TextYAlignment>(state, index));
                else if (key == "PlaceholderText" && object.kind() == GuiObject::Kind::TextBox)
                    object.setPlaceholderText(luaL_checkstring(state, index));
                else if (key == "ClearTextOnFocus" && object.kind() == GuiObject::Kind::TextBox)
                    object.setClearTextOnFocus(luaL_checkboolean(state, index));
                else if (key == "Image" && object.hasImage()) object.setImage(luaL_checkstring(state, index));
                else if (key == "ScaleType" && object.hasImage()) object.setScaleType(checkEnum<ui::ScaleType>(state, index));
                else if (key == "CanvasSize" && object.isScrolling()) object.setCanvasSize(checkUDim2(state, index));
                else if (key == "CanvasPosition" && object.isScrolling())
                    object.setCanvasPosition(checkVector2(state, index));
                else if (key == "ScrollingEnabled" && object.isScrolling())
                    object.setScrollingEnabled(luaL_checkboolean(state, index));
                else if (key == "ScrollBarThickness" && object.isScrolling())
                    object.setScrollBarThickness(checkFinite(state, index, "ScrollBarThickness"));
                else if (const auto prop = scriptStyleProp(key)) setStyle(state, object, *prop, index);
                else return false;
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            return true;
        }

        bool pushModifierProperty(lua_State *state, Instance &instance, const std::string_view key) {
            if (auto *screen = dynamic_cast<ScreenGui *>(&instance)) {
                if (key == "Enabled") lua_pushboolean(state, screen->enabled());
                else if (key == "DisplayOrder") lua_pushnumber(state, screen->displayOrder());
                else return false;
            } else if (auto *corner = dynamic_cast<UICorner *>(&instance)) {
                if (key == "CornerRadius") pushUDim(state, corner->cornerRadius);
                else return false;
            } else if (auto *stroke = dynamic_cast<UIStroke *>(&instance)) {
                if (key == "Enabled") lua_pushboolean(state, stroke->enabled);
                else if (key == "Thickness") lua_pushnumber(state, stroke->thickness);
                else if (key == "Color") scripting::detail::pushColor(state, stroke->color);
                else if (key == "Transparency") lua_pushnumber(state, stroke->transparency);
                else return false;
            } else if (auto *padding = dynamic_cast<UIPadding *>(&instance)) {
                if (key == "PaddingLeft") pushUDim(state, padding->left);
                else if (key == "PaddingRight") pushUDim(state, padding->right);
                else if (key == "PaddingTop") pushUDim(state, padding->top);
                else if (key == "PaddingBottom") pushUDim(state, padding->bottom);
                else return false;
            } else if (auto *list = dynamic_cast<UIListLayout *>(&instance)) {
                if (key == "FillDirection") pushEnum(state, list->fillDirection);
                else if (key == "Padding") pushUDim(state, list->padding);
                else if (key == "HorizontalAlignment") pushEnum(state, list->horizontalAlignment);
                else if (key == "VerticalAlignment") pushEnum(state, list->verticalAlignment);
                else if (key == "SortOrder") pushEnum(state, list->sortOrder);
                else return false;
            } else if (auto *grid = dynamic_cast<UIGridLayout *>(&instance)) {
                if (key == "CellSize") pushUDim2(state, grid->cellSize);
                else if (key == "CellPadding") pushUDim2(state, grid->cellPadding);
                else if (key == "FillDirection") pushEnum(state, grid->fillDirection);
                else if (key == "HorizontalAlignment") pushEnum(state, grid->horizontalAlignment);
                else if (key == "VerticalAlignment") pushEnum(state, grid->verticalAlignment);
                else if (key == "SortOrder") pushEnum(state, grid->sortOrder);
                else return false;
            } else if (auto *size = dynamic_cast<UISizeConstraint *>(&instance)) {
                if (key == "MinSize") pushVector2(state, size->minSize);
                else if (key == "MaxSize") pushVector2(state, size->maxSize);
                else return false;
            } else if (auto *aspect = dynamic_cast<UIAspectRatioConstraint *>(&instance)) {
                if (key == "AspectRatio") lua_pushnumber(state, aspect->aspectRatio);
                else if (key == "AspectType") pushEnum(state, aspect->aspectType);
                else if (key == "DominantAxis") pushEnum(state, aspect->dominantAxis);
                else return false;
            } else {
                return false;
            }
            return true;
        }

        float checkNonNegative(lua_State *state, const int index, const char *what) {
            const float value = checkFinite(state, index, what);
            if (value < 0.0f)
                luaL_error(state, "%s must not be negative", what);
            return value;
        }

        bool setModifierProperty(lua_State *state, Instance &instance, const std::string_view key, const int index) {
            if (auto *screen = dynamic_cast<ScreenGui *>(&instance)) {
                if (key == "Enabled") screen->setEnabled(luaL_checkboolean(state, index));
                else if (key == "DisplayOrder")
                    screen->setDisplayOrder(static_cast<int>(checkFinite(state, index, "DisplayOrder")));
                else return false;
            } else if (auto *corner = dynamic_cast<UICorner *>(&instance)) {
                if (key == "CornerRadius") corner->cornerRadius = checkUDim(state, index);
                else return false;
            } else if (auto *stroke = dynamic_cast<UIStroke *>(&instance)) {
                if (key == "Enabled") stroke->enabled = luaL_checkboolean(state, index);
                else if (key == "Thickness") stroke->thickness = checkNonNegative(state, index, "Thickness");
                else if (key == "Color") stroke->color = scripting::detail::checkColor(state, index);
                else if (key == "Transparency") stroke->transparency = checkFinite(state, index, "Transparency");
                else return false;
            } else if (auto *padding = dynamic_cast<UIPadding *>(&instance)) {
                if (key == "PaddingLeft") padding->left = checkUDim(state, index);
                else if (key == "PaddingRight") padding->right = checkUDim(state, index);
                else if (key == "PaddingTop") padding->top = checkUDim(state, index);
                else if (key == "PaddingBottom") padding->bottom = checkUDim(state, index);
                else return false;
            } else if (auto *list = dynamic_cast<UIListLayout *>(&instance)) {
                if (key == "FillDirection") list->fillDirection = checkEnum<ui::FillDirection>(state, index);
                else if (key == "Padding") list->padding = checkUDim(state, index);
                else if (key == "HorizontalAlignment")
                    list->horizontalAlignment = checkEnum<ui::HorizontalAlignment>(state, index);
                else if (key == "VerticalAlignment")
                    list->verticalAlignment = checkEnum<ui::VerticalAlignment>(state, index);
                else if (key == "SortOrder") list->sortOrder = checkEnum<ui::SortOrder>(state, index);
                else return false;
            } else if (auto *grid = dynamic_cast<UIGridLayout *>(&instance)) {
                if (key == "CellSize") grid->cellSize = checkUDim2(state, index);
                else if (key == "CellPadding") grid->cellPadding = checkUDim2(state, index);
                else if (key == "FillDirection") grid->fillDirection = checkEnum<ui::FillDirection>(state, index);
                else if (key == "HorizontalAlignment")
                    grid->horizontalAlignment = checkEnum<ui::HorizontalAlignment>(state, index);
                else if (key == "VerticalAlignment")
                    grid->verticalAlignment = checkEnum<ui::VerticalAlignment>(state, index);
                else if (key == "SortOrder") grid->sortOrder = checkEnum<ui::SortOrder>(state, index);
                else return false;
            } else if (auto *size = dynamic_cast<UISizeConstraint *>(&instance)) {
                if (key == "MinSize") size->minSize = glm::max(checkVector2(state, index), glm::vec2{0.0f});
                else if (key == "MaxSize") size->maxSize = glm::max(checkVector2(state, index), glm::vec2{0.0f});
                else return false;
            } else if (auto *aspect = dynamic_cast<UIAspectRatioConstraint *>(&instance)) {
                if (key == "AspectRatio") {
                    const float ratio = checkFinite(state, index, "AspectRatio");
                    if (ratio <= 0.0f)
                        luaL_error(state, "AspectRatio must be positive");
                    aspect->aspectRatio = ratio;
                } else if (key == "AspectType") aspect->aspectType = checkEnum<ui::AspectType>(state, index);
                else if (key == "DominantAxis") aspect->dominantAxis = checkEnum<ui::DominantAxis>(state, index);
                else return false;
            } else {
                return false;
            }
            return true;
        }

        // ---- game.UiService --------------------------------------------------------------

        UiService &serviceFrom(lua_State *state) {
            return *static_cast<UiService *>(lua_touserdata(state, lua_upvalueindex(1)));
        }

        int getSurfaceSize(lua_State *state) {
            pushVector2(state, serviceFrom(state).surfaceSize());
            return 1;
        }

        int isPointerOverUi(lua_State *state) {
            lua_pushboolean(state, serviceFrom(state).pointerOverUi() ? 1 : 0);
            return 1;
        }

        int isTextBoxFocused(lua_State *state) {
            lua_pushboolean(state, serviceFrom(state).capturesKeyboard() ? 1 : 0);
            return 1;
        }

        void pushArgument(lua_State *state, const float value) { lua_pushnumber(state, value); }
        void pushArgument(lua_State *state, const bool value) { lua_pushboolean(state, value ? 1 : 0); }
    }

    class UiBridge::Impl {
    public:
        Impl(lua_State *state, Invoke invoke) : state{state}, invoke{std::move(invoke)} {}

        struct Entry {
            std::string name;
            std::shared_ptr<Signal> signal;
            // Disconnects the native event (Connections have per-signature types).
            std::function<void()> disconnect;
        };
        struct ObjectSignals {
            Event<Instance *>::Connection destroying;
            std::vector<Entry> entries;
        };

        ~Impl() {
            for (auto &[object, signals] : objects) {
                signals.destroying.disconnect();
                for (Entry &entry : signals.entries) {
                    entry.disconnect();
                    invalidateSignal(*entry.signal);
                }
            }
        }

        void forget(GuiObject *object) {
            const auto found = objects.find(object);
            if (found == objects.end())
                return;
            found->second.destroying.disconnect();
            for (Entry &entry : found->second.entries) {
                entry.disconnect();
                invalidateSignal(*entry.signal);
            }
            objects.erase(found);
        }

        template <typename... Args>
        void pushEvent(lua_State *thread, GuiObject &object, const std::string_view name, Event<Args...> &event) {
            auto found = objects.find(&object);
            if (found == objects.end()) {
                // Signals die with their object, so a destroyed address is
                // never reused with stale listeners.
                ObjectSignals signals;
                GuiObject *raw = &object;
                signals.destroying = object.Destroying.connect([this, raw](Instance *) { forget(raw); });
                found = objects.emplace(raw, std::move(signals)).first;
            }
            for (const Entry &entry : found->second.entries) {
                if (entry.name == name) {
                    pushSignal(thread, entry.signal);
                    return;
                }
            }
            auto signal = std::make_shared<Signal>(state);
            auto connection = event.connect([this, signal](Args... args) {
                dispatchSignal(*signal, invoke, [args...](lua_State *callee) {
                    (pushArgument(callee, args), ...);
                    return static_cast<int>(sizeof...(Args));
                }, diagnostics);
            });
            found->second.entries.push_back({std::string{name}, signal, [connection] { connection.disconnect(); }});
            pushSignal(thread, signal);
        }

        bool pushGuiEvent(lua_State *thread, GuiObject &object, const std::string_view key) {
            if (key == "Activated") pushEvent(thread, object, key, object.Activated);
            else if (key == "MouseButton1Click") pushEvent(thread, object, key, object.MouseButton1Click);
            else if (key == "MouseButton2Click") pushEvent(thread, object, key, object.MouseButton2Click);
            else if (key == "MouseEnter") pushEvent(thread, object, key, object.MouseEnter);
            else if (key == "MouseLeave") pushEvent(thread, object, key, object.MouseLeave);
            else if (key == "MouseMoved") pushEvent(thread, object, key, object.MouseMoved);
            else if (key == "MouseButton1Down") pushEvent(thread, object, key, object.MouseButton1Down);
            else if (key == "MouseButton1Up") pushEvent(thread, object, key, object.MouseButton1Up);
            else if (key == "MouseButton2Down") pushEvent(thread, object, key, object.MouseButton2Down);
            else if (key == "MouseButton2Up") pushEvent(thread, object, key, object.MouseButton2Up);
            else if (key == "Focused" && object.kind() == GuiObject::Kind::TextBox)
                pushEvent(thread, object, key, object.Focused);
            else if (key == "FocusLost" && object.kind() == GuiObject::Kind::TextBox)
                pushEvent(thread, object, key, object.FocusLost);
            else if (key == "TextChanged" && object.hasText()) pushEvent(thread, object, key, object.TextChanged);
            else return false;
            return true;
        }

        void installValues() {
            installValueType(state, udimMeta, udimIndex, udimEquals, udimToString);
            installValueType(state, udim2Meta, udim2Index, udim2Equals, udim2ToString);
            lua_newtable(state);
            lua_pushcfunction(state, udimNew, "UDim.new");
            lua_setfield(state, -2, "new");
            lua_setglobal(state, "UDim");
            lua_newtable(state);
            lua_pushcfunction(state, udim2New, "UDim2.new");
            lua_setfield(state, -2, "new");
            lua_pushcfunction(state, udim2FromScale, "UDim2.fromScale");
            lua_setfield(state, -2, "fromScale");
            lua_pushcfunction(state, udim2FromOffset, "UDim2.fromOffset");
            lua_setfield(state, -2, "fromOffset");
            lua_setglobal(state, "UDim2");
            lua_newtable(state);
            lua_pushcfunction(state, vector2New, "Vector2.new");
            lua_setfield(state, -2, "new");
            lua_setglobal(state, "Vector2");
        }

        void install(UiService &service) {
            scripting::detail::installSignalMetatables(state);
            lua_getglobal(state, "game");
            if (!lua_istable(state, -1)) {
                lua_pop(state, 1);
                return;
            }
            lua_newtable(state);
            const auto method = [&](const char *name, lua_CFunction function) {
                lua_pushlightuserdata(state, &service);
                lua_pushcclosure(state, function, name, 1);
                lua_setfield(state, -2, name);
            };
            method("GetSurfaceSize", getSurfaceSize);
            method("IsPointerOverUi", isPointerOverUi);
            method("IsTextBoxFocused", isTextBoxFocused);
            lua_setreadonly(state, -1, true);
            lua_setfield(state, -2, "UiService");
            lua_pop(state, 1);
        }

        lua_State *state;
        Invoke invoke;
        std::unordered_map<GuiObject *, ObjectSignals> objects;
        std::vector<std::string> diagnostics;
    };

    UiBridge::UiBridge(lua_State *state, Invoke invoke) : impl_{std::make_unique<Impl>(state, std::move(invoke))} {}
    UiBridge::~UiBridge() = default;
    void UiBridge::installValues() { impl_->installValues(); }
    void UiBridge::install(UiService &service) { impl_->install(service); }
    std::vector<std::string> UiBridge::takeDiagnostics() { return std::exchange(impl_->diagnostics, {}); }

    bool UiBridge::pushMember(lua_State *state, Instance &instance, const std::string_view key) {
        if (auto *object = dynamic_cast<GuiObject *>(&instance))
            return pushGuiProperty(state, *object, key) || impl_->pushGuiEvent(state, *object, key);
        return pushModifierProperty(state, instance, key);
    }

    bool UiBridge::setMember(lua_State *state, Instance &instance, const std::string_view key, const int valueIndex) {
        if (auto *object = dynamic_cast<GuiObject *>(&instance))
            return setGuiProperty(state, *object, key, valueIndex);
        return setModifierProperty(state, instance, key, valueIndex);
    }

    namespace scripting::detail {
        std::unique_ptr<Instance> createUiInstance(const std::string_view className) {
            if (className == "ScreenGui") return std::make_unique<ScreenGui>();
            if (className == "Frame") return std::make_unique<Frame>();
            if (className == "TextLabel") return std::make_unique<TextLabel>();
            if (className == "TextButton") return std::make_unique<TextButton>();
            if (className == "TextBox") return std::make_unique<TextBox>();
            if (className == "ImageLabel") return std::make_unique<ImageLabel>();
            if (className == "ImageButton") return std::make_unique<ImageButton>();
            if (className == "ScrollingFrame") return std::make_unique<ScrollingFrame>();
            if (className == "UICorner") return std::make_unique<UICorner>();
            if (className == "UIStroke") return std::make_unique<UIStroke>();
            if (className == "UIPadding") return std::make_unique<UIPadding>();
            if (className == "UIListLayout") return std::make_unique<UIListLayout>();
            if (className == "UIGridLayout") return std::make_unique<UIGridLayout>();
            if (className == "UISizeConstraint") return std::make_unique<UISizeConstraint>();
            if (className == "UIAspectRatioConstraint") return std::make_unique<UIAspectRatioConstraint>();
            return nullptr;
        }
    }
}
