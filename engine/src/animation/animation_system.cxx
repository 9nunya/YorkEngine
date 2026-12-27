#include "engine/animation/animation_system.hxx"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <thread>

#include "engine/animation/animator_instance.hxx"
#include "engine/animation/motion_matcher_instance.hxx"
#include "engine/core/world/world.hxx"
#include "engine/physics/detail/workers.hxx"
#include "engine/render/mesh_part_instance.hxx"

namespace york::engine {
    AnimationSystem::AnimationSystem(World &world) : world_{world} {
        descendantAdded_ = world_.DescendantAdded.connect([this](Instance *, Instance *subtree) {
            track(*subtree);
            for (Instance *descendant : subtree->descendants())
                track(*descendant);
        });
        descendantRemoving_ = world_.DescendantRemoving.connect([this](Instance *, Instance *subtree) {
            untrack(*subtree);
            for (Instance *descendant : subtree->descendants())
                untrack(*descendant);
        });
        for (Instance *descendant : world_.descendants())
            track(*descendant);
    }

    AnimationSystem::~AnimationSystem() {
        clothWorkers_.reset();
        descendantAdded_.disconnect();
        descendantRemoving_.disconnect();
        for (auto &[mesh, entry] : meshes_)
            entry.skinChanged.disconnect();
    }

    void AnimationSystem::track(Instance &instance) {
        if (auto *matcher = dynamic_cast<MotionMatcherInstance *>(&instance)) {
            if (std::find(matchers_.begin(), matchers_.end(), matcher) == matchers_.end())
                matchers_.push_back(matcher);
            return;
        }
        if (auto *animator = dynamic_cast<AnimatorInstance *>(&instance)) {
            if (std::find(animators_.begin(), animators_.end(), animator) == animators_.end())
                animators_.push_back(animator);
            return;
        }
        if (auto *mesh = dynamic_cast<MeshPartInstance *>(&instance); mesh != nullptr && !meshes_.contains(mesh)) {
            TrackedMesh entry;
            // A new skeleton invalidates joint indices every Animator holds.
            entry.skinChanged = mesh->SkinChanged.connect([this] {
                for (AnimatorInstance *animator : animators_)
                    animator->invalidateBindings();
            });
            meshes_.emplace(mesh, std::move(entry));
        }
    }

    void AnimationSystem::untrack(Instance &instance) {
        if (auto *matcher = dynamic_cast<MotionMatcherInstance *>(&instance)) {
            std::erase(matchers_, matcher);
            return;
        }
        if (auto *animator = dynamic_cast<AnimatorInstance *>(&instance)) {
            std::erase(animators_, animator);
            // Out of the World nothing is posed; events it queued must not
            // fire later, when it may be put back.
            animator->discardPendingEvents();
            return;
        }
        if (auto *mesh = dynamic_cast<MeshPartInstance *>(&instance)) {
            if (const auto found = meshes_.find(mesh); found != meshes_.end()) {
                found->second.skinChanged.disconnect();
                meshes_.erase(found);
            }
        }
    }

    void AnimationSystem::update(const float deltaSeconds) {
        clothSeconds_ += deltaSeconds;
        // Base pose first: Animators then blend over what matchers wrote.
        const std::vector<MotionMatcherInstance *> matchers = matchers_;
        for (MotionMatcherInstance *matcher : matchers) {
            try {
                matcher->update(deltaSeconds);
            } catch (const std::exception &error) {
                diagnostics_.push_back("MotionMatcher " + matcher->name() + ": " + error.what());
            }
        }

        // A snapshot: nothing here runs scripts, but Animators only see the
        // World as it was when the frame started.
        const std::vector<AnimatorInstance *> animators = animators_;
        for (AnimatorInstance *animator : animators) {
            try {
                animator->update(deltaSeconds);
            } catch (const std::exception &error) {
                diagnostics_.push_back("Animator " + animator->name() + ": " + error.what());
            }
        }

        // Listeners may stop, play, load or destroy anything, including the
        // Animator that owns a track; the shared_ptrs keep tracks alive.
        std::vector<std::shared_ptr<AnimationTrack>> pending;
        for (AnimatorInstance *animator : animators_)
            animator->collectPendingEvents(pending);
        for (const auto &track : pending)
            track->firePendingEvents();
    }

    void AnimationSystem::prepareRender(const std::optional<glm::vec3> eye) {
        // Cloth advances by the animation time since the last rendered
        // frame: once per frame however many views render it, and not at all
        // while the game is paused.
        const float clothSeconds = clothSeconds_;
        clothSeconds_ = 0.0f;
        // Opt-in cost report (YORK_FRAME_TIMING=1), like the renderer's.
        using Clock = std::chrono::steady_clock;
        static const bool timed = std::getenv("YORK_FRAME_TIMING") != nullptr;
        static Clock::time_point lastReport = Clock::now();
        static double clothMs = 0.0, seconds = 0.0;
        static std::uint64_t frames = 0, garments = 0;
        const auto started = Clock::now();

        if (!clothWorkers_) {
            const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
            clothWorkers_ = std::make_unique<physics::detail::Workers>(std::clamp(cores / 2, 1u, 6u));
        }
        // Skinning first. A mesh's first skin reallocates its buffer and fires
        // VisualChanged, so that runs here; every other skin writes only the
        // mesh's own buffers and runs across the workers (CPU skinning of a
        // crowd's bodies and garments was the biggest per-frame cost).
        cloth_.clear();
        skinQueue_.clear();
        for (auto &[mesh, entry] : meshes_)
            mesh->adoptPose();
        for (auto &[mesh, entry] : meshes_) {
            if (!mesh->skinningDirty())
                continue;
            if (mesh->skinsInPlace())
                skinQueue_.push_back(mesh);
            else {
                mesh->prepareSkin();
                if (mesh->skinsOnGpu()) mesh->VisualChanged.fire();
            }
        }
        if (!skinQueue_.empty()) {
            clothErrors_.assign(skinQueue_.size(), {});
            clothWorkers_->parallelFor(skinQueue_.size(), [&](const std::size_t begin, const std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    try {
                        skinQueue_[i]->prepareSkin();
                    } catch (const std::exception &error) {
                        clothErrors_[i] = error.what();
                    }
                }
            });
            for (std::size_t i = 0; i < skinQueue_.size(); ++i)
                if (skinQueue_[i]->skinsOnGpu()) skinQueue_[i]->VisualChanged.fire();
            for (std::size_t i = 0; i < skinQueue_.size(); ++i)
                if (!clothErrors_[i].empty())
                    diagnostics_.push_back("Skinning " + skinQueue_[i]->name() + ": " + clothErrors_[i]);
        }
        for (auto &[mesh, entry] : meshes_) {
            if (!mesh->clothEnabled()) continue;
            if (eye && glm::length(mesh->worldPFrame().position - *eye) > ClothRange) {
                // Too far to see it move: rest on the pose, re-prime when near.
                mesh->resetCloth();
                continue;
            }
            try {
                mesh->prepareCloth();
            } catch (const std::exception &error) {
                diagnostics_.push_back("Cloth " + mesh->name() + ": " + error.what());
                mesh->disableCloth();
                continue;
            }
            cloth_.push_back(mesh);
        }
        garments += cloth_.size();
        if (!cloth_.empty()) {
            clothErrors_.assign(cloth_.size(), {});
            clothWorkers_->parallelFor(cloth_.size(), [&](const std::size_t begin, const std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    try {
                        cloth_[i]->stepCloth(clothSeconds);
                    } catch (const std::exception &error) {
                        clothErrors_[i] = error.what();
                    }
                }
            });
            for (std::size_t i = 0; i < cloth_.size(); ++i) {
                if (clothErrors_[i].empty()) continue;
                diagnostics_.push_back("Cloth " + cloth_[i]->name() + ": " + clothErrors_[i]);
                cloth_[i]->disableCloth();
            }
        }

        if (timed) {
            clothMs += std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            seconds += clothSeconds;
            ++frames;
            if (const auto now = Clock::now(); now - lastReport >= std::chrono::seconds{1}) {
                std::cerr << "[frame] skinning+cloth " << clothMs / static_cast<double>(frames) << " ms/frame ("
                          << static_cast<double>(garments) / static_cast<double>(frames) << " cloth garments, "
                          << 1000.0 * seconds / static_cast<double>(frames) << " ms steps)\n";
                clothMs = seconds = 0.0;
                frames = garments = 0;
                lastReport = now;
            }
        }
    }
}
