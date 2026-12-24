#ifndef YORK_ENGINE_EVENT_HXX
#define YORK_ENGINE_EVENT_HXX

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace york::engine {
    // A small, synchronous signal. Connections remain active until explicitly
    // disconnected or until the Event is destroyed. Firing uses a slot snapshot,
    // so listeners may connect or disconnect listeners while an event is running.
    template <typename... Args>
    class Event {
    private:
        struct State;

        struct Slot {
            uint64_t id{};
            bool connected{true};
            std::function<void(Args...)> callback;
            std::weak_ptr<State> owner;
        };

        struct State {
            uint64_t nextId{1};
            std::vector<std::shared_ptr<Slot>> slots;
            // Nested fire() calls in progress; disconnected slots are erased
            // only by the outermost one, so indices stay valid while firing.
            unsigned firing{};
            // Connected slots only: a disconnected slot still occupies `slots`
            // until a sweep, but no longer counts as a listener.
            std::size_t live{};
        };

    public:
        class Connection {
        public:
            Connection() = default;

            void disconnect() const noexcept {
                if (const auto slot = slot_.lock()) {
                    if (slot->connected) {
                        slot->connected = false;
                        if (const auto state = state_.lock()) {
                            if (state->live > 0) --state->live;
                            // Sweep dead slots outside a fire so toggling a listener
                            // on and off with no events cannot grow the list.
                            if (state->firing == 0 && state->slots.size() > state->live + 16)
                                std::erase_if(state->slots, [](const auto &entry) { return !entry->connected; });
                        }
                    }
                }
            }

            [[nodiscard]] bool connected() const noexcept {
                const auto slot = slot_.lock();
                return slot && slot->connected && !state_.expired();
            }

        private:
            friend class Event;
            explicit Connection(const std::shared_ptr<Slot> &slot)
                : slot_{slot}, state_{slot->owner.lock()} {}

            std::weak_ptr<Slot> slot_;
            std::weak_ptr<State> state_;
        };

        Event() : state_{std::make_shared<State>()} {}
        Event(const Event &) = delete;
        Event &operator=(const Event &) = delete;

        [[nodiscard]] Connection connect(std::function<void(Args...)> callback) {
            auto slot = std::make_shared<Slot>();
            slot->id = state_->nextId++;
            slot->callback = std::move(callback);
            slot->owner = state_;
            state_->slots.push_back(slot);
            ++state_->live;
            return Connection{slot};
        }

        // True if any connected listener exists (a disconnected slot does not count).
        [[nodiscard]] bool hasListeners() const noexcept { return state_->live > 0; }

        void fire(Args... args) const {
            // Most events on most instances have no listeners: no work at all.
            if (state_->slots.empty())
                return;
            // Keep state alive if a callback destroys the object that owns Event.
            const auto state = state_;
            // Listeners connected during this fire are appended past `count`
            // and wait for the next one, as with a copied snapshot, but without
            // copying (and reference-counting) every slot on every fire.
            const std::size_t count = state->slots.size();
            ++state->firing;
            for (std::size_t index = 0; index < count; ++index) {
                Slot &slot = *state->slots[index];
                if (!slot.connected)
                    continue;
                try {
                    slot.callback(args...);
                } catch (...) {
                    // One listener must not interrupt lifecycle notifications
                    // or leave the owning Instance tree half-mutated.
                }
            }
            if (--state->firing == 0)
                std::erase_if(state->slots, [](const auto &slot) {
                    return !slot->connected;
                });
        }

    private:
        std::shared_ptr<State> state_;
    };
}

#endif // YORK_ENGINE_EVENT_HXX
