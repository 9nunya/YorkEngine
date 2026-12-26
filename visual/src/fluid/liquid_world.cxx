#include "fluid/liquid_world.hxx"

#include <string>
#include <iostream>
#include <format>
#include <cstdlib>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <limits>

namespace york::fluid {
    namespace {
        // Metres the grid's origin sits below the lowest place the liquid
        // can be, besides its motion: a particle under the origin would be
        // held at the grid's edge.
        constexpr float kMargin = 0.3f;
        // Spilled liquid is gathered toward a particle per cube this wide (m)...
        constexpr float kSpillCell = 0.04f;
        // ...and goes back onto the surface below when it has not grown for
        // this long (s) and is still less than a particle.
        constexpr float kSpillIdle = 0.3f;
    }

    LiquidWorld::LiquidWorld(compute::Context &context, MpmSolver::Settings settings)
        : context_{context}, solver_{context, settings}, surface_{std::make_unique<SurfaceLayer>(context)} {}

    std::vector<std::pair<std::string, double>> LiquidWorld::timings() {
        std::vector<std::pair<std::string, double>> all = solver_.timings();
        for (auto &entry : surface_->timings())
            all.push_back(std::move(entry));
        return all;
    }

    double LiquidWorld::spillReservoir() const noexcept {
        double total = 0.0;
        for (const auto &[key, gathered] : spills_)
            total += gathered.volume;
        return total;
    }

    void LiquidWorld::gatherSpills(const SurfaceReport &report) {
        for (const SurfaceSpill &spill : report.spills) {
            if (spill.units == 0 || spill.material >= MpmSolver::kMaxMaterials)
                continue;
            const double volume = static_cast<double>(spill.units) * SurfaceLayer::kVolumeUnit;
            const glm::ivec3 cell{glm::floor(spill.position / kSpillCell)};
            Gathered &g = spills_[{spill.material, cell.x, cell.y, cell.z}];
            g.volume += volume;
            g.position += spill.position * static_cast<float>(volume);
            g.velocity += spill.velocity * static_cast<float>(volume);
            g.idle = 0.0f;
        }
    }

    void LiquidWorld::emitSpills(const float dt) {
        if (spills_.empty())
            return;
        const double particle = solver_.particleVolume();
        const auto known = static_cast<uint32_t>(solver_.materials().size());
        std::vector<EmitParticle> emits;
        for (auto it = spills_.begin(); it != spills_.end();) {
            const uint32_t material = std::get<0>(it->first);
            Gathered &g = it->second;
            g.idle += dt;
            const glm::vec3 at = g.position / static_cast<float>(g.volume);
            const glm::vec3 velocity = g.velocity / static_cast<float>(g.volume);
            const auto whole = static_cast<int>(std::floor(g.volume / particle));
            if (whole > 0 && material < known) {
                // A column of drops leaving the edge, one spacing apart.
                for (int i = 0; i < whole; ++i)
                    emits.push_back(EmitParticle{at - glm::vec3{0.0f, solver_.particleSpacing() * static_cast<float>(i), 0.0f},
                                                 material, velocity, 0.0f});
                const double left = g.volume - whole * particle;
                const auto keep = static_cast<float>(left / g.volume);
                g.position *= keep;
                g.velocity *= keep;
                g.volume = left;
            }
            if (g.volume <= 0.0 || (g.idle > kSpillIdle && g.volume < particle)) {
                // Too little for a particle: straight onto the surface under it.
                if (g.volume > 0.0)
                    deposits_.push_back(SurfaceDeposit{at, static_cast<float>(g.volume), material});
                it = spills_.erase(it);
            } else {
                ++it;
            }
        }
        if (!emits.empty()) {
            LiquidFrame frame;
            frame.emits = std::move(emits);
            // Through apply() so the grid is placed under them.
            const float kept = dt_;
            const glm::vec3 gravity = gravity_;
            const auto colliders = std::move(colliders_);
            const float killBelow = killBelow_;
            const uint32_t absorb = absorbMask_, spray = sprayMask_, waterMask = waterMask_;
            const auto waters = waters_;
            const uint64_t sequence = sequence_;
            apply(frame);
            dt_ = kept;
            gravity_ = gravity;
            colliders_ = colliders;
            killBelow_ = killBelow;
            absorbMask_ = absorb;
            sprayMask_ = spray;
            waters_ = waters;
            waterMask_ = waterMask;
            sequence_ = sequence;
        }
    }

    void LiquidWorld::apply(const LiquidFrame &frame) {
        if (!frame.materials.empty()) {
            const std::size_t count = std::min<std::size_t>(frame.materials.size(), MpmSolver::kMaxMaterials);
            while (solver_.materials().size() < count)
                solver_.addMaterial(frame.materials[solver_.materials().size()]);
            for (std::size_t i = 0; i < count; ++i)
                solver_.setMaterial(static_cast<uint32_t>(i), frame.materials[i]);
        }
        if (frame.clearMask != 0)
            solver_.removeMaterials(frame.clearMask);
        // One step's travel either way of where each new particle or drop starts.
        const auto reached = [&](const glm::vec3 position, const glm::vec3 velocity) {
            const glm::vec3 reach = glm::abs(velocity) * kMaxStep;
            const glm::vec3 lo = position - reach;
            const glm::vec3 hi = position + reach;
            emitMin_ = emitted_ ? glm::min(emitMin_, lo) : lo;
            emitMax_ = emitted_ ? glm::max(emitMax_, hi) : hi;
            emitSpeed_ = emitted_ ? std::max(emitSpeed_, glm::length(velocity)) : glm::length(velocity);
            emitted_ = true;
        };
        if (!frame.spray.empty()) {
            const auto known = static_cast<uint32_t>(solver_.materials().size());
            std::vector<SprayDrop> kept;
            kept.reserve(frame.spray.size());
            for (const SprayDrop &drop : frame.spray)
                if (drop.material < known) {
                    kept.push_back(drop);
                    reached(drop.position, drop.velocity);
                }
            solver_.emitSpray(kept);
        }
        if (!frame.emits.empty()) {
            for (const EmitParticle &particle : frame.emits)
                reached(particle.position, particle.velocity);
            // Material ids the solver does not hold yet are dropped, as the
            // solver would refuse them.
            const auto known = static_cast<uint32_t>(solver_.materials().size());
            if (std::ranges::all_of(frame.emits, [known](const EmitParticle &p) { return p.material < known; })) {
                solver_.emit(frame.emits);
            } else {
                std::vector<EmitParticle> kept;
                for (const EmitParticle &particle : frame.emits)
                    if (particle.material < known)
                        kept.push_back(particle);
                solver_.emit(kept);
            }
        }
        if (!frame.surface.materials.empty()) {
            surfaceMaterials_ = frame.surface.materials;
            focus_ = frame.surface.focus;
            ground_ = frame.surface.ground;
            groundVersion_ = frame.surface.groundVersion;
            terrain_ = frame.surface.terrain;
        }
        deposits_.insert(deposits_.end(), frame.surface.deposits.begin(), frame.surface.deposits.end());
        surfaceClear_ |= frame.clearMask;
        if (frame.clearMask != 0)
            std::erase_if(spills_, [&](const auto &entry) { return (frame.clearMask >> std::get<0>(entry.first)) & 1u; });
        if (frame.dt > 0.0f)
            dt_ = std::min(dt_ + frame.dt, kMaxStep);
        gravity_ = frame.gravity;
        colliders_ = frame.colliders;
        killBelow_ = frame.killBelow;
        absorbMask_ = frame.absorbMask;
        sprayMask_ = frame.sprayMask;
        waters_ = frame.waters;
        waterMask_ = frame.waterMask;
        sequence_ = frame.sequence;
    }

    bool LiquidWorld::due() const noexcept {
        const bool solve = dt_ > 0.0f && !solver_.materials().empty() && (hasParticles() || emitted_ || !spills_.empty());
        // The layer steps while it holds liquid, and once to clear a liquid's
        // residue.
        const bool layer = !surfaceMaterials_.empty() &&
            ((dt_ > 0.0f && surfaceActive()) || (surfaceClear_ != 0 && frame_ > 0));
        return solve || layer;
    }

    uint64_t LiquidWorld::record(const vk::CommandBuffer commands) {
        if (!due())
            return 0;
        emitSpills(dt_);
        uint64_t solved = 0;
        if (dt_ > 0.0f && !solver_.materials().empty() && (hasParticles() || emitted_))
            solved = recordSolver(commands);
        uint64_t layered = 0;
        if (!surfaceMaterials_.empty() && (solved != 0 || surfaceActive() || surfaceClear_ != 0)) {
            SurfaceStep step;
            step.dt = dt_;
            step.gravity = glm::length(gravity_);
            step.focus = focus_;
            step.materials = surfaceMaterials_;
            step.ground = ground_;
            step.groundVersion = groundVersion_;
            step.terrain = terrain_ ? &*terrain_ : nullptr;
            step.deposits = deposits_;
            step.clearMask = surfaceClear_;
            if (solved != 0) {
                // The films and spray deposits the solver hands over this frame.
                step.solver = &solver_;
                const auto colliders = std::min<std::size_t>(colliders_.size(), solver_.settings().maxColliders);
                for (std::size_t i = 0; i < std::min<std::size_t>(colliders, 128); ++i)
                    if (colliders_[i].absorbs && colliders_[i].toLayer)
                        step.layerColliders[i / 32] |= 1u << (i % 32);
                step.hint = drawn_;
            }
            layered = surface_->record(commands, step);
            deposits_.clear();
            surfaceClear_ = 0;
        }
        dt_ = 0.0f;
        if (solved == 0 && layered == 0)
            return 0;
        pairs_.push_back(Pair{++frame_, solved, layered, sequence_});
        return frame_;
    }

    uint64_t LiquidWorld::recordSolver(const vk::CommandBuffer commands) {
        // Simulated time since the newest report, this step included.
        float since = dt_;
        for (const Recorded &entry : recorded_)
            if (entry.frame > knownFrame_)
                since += entry.dt;
        bool any = false;
        glm::vec3 lo{0.0f}, hi{0.0f};
        const auto take = [&](const glm::vec3 a, const glm::vec3 b) {
            lo = any ? glm::min(lo, a) : a;
            hi = any ? glm::max(hi, b) : b;
            any = true;
        };
        const float g = glm::length(gravity_);
        if (known_) {
            const float grow = knownSpeed_ * since + 0.5f * g * since * since;
            take(known_->first - glm::vec3{grow}, known_->second + glm::vec3{grow});
        } else if (drawn_ && hasParticles()) {
            // No report back yet: where it was last drawn, moved on by this step.
            const float grow = solver_.settings().maxSpeed * dt_;
            take(drawn_->first - glm::vec3{grow}, drawn_->second + glm::vec3{grow});
        }
        // Emits of frames the newest report does not cover yet (a grid placed
        // above them would hold them at its edge), moved on since.
        float after = dt_;
        for (auto entry = recorded_.rbegin(); entry != recorded_.rend() && entry->frame > knownFrame_; ++entry) {
            after += entry->dt;
            if (entry->emitted) {
                const float grow = entry->emitSpeed * after + 0.5f * g * after * after;
                take(entry->emitMin - glm::vec3{grow}, entry->emitMax + glm::vec3{grow});
            }
        }
        if (emitted_) {
            const float fall = 0.5f * g * dt_ * dt_;
            take(emitMin_ - glm::vec3{fall}, emitMax_ + glm::vec3{fall});
        }
        drawn_ = std::pair{lo, hi};

        StepParams params;
        params.dt = dt_;
        params.gravity = gravity_;
        params.domainMin = lo - glm::vec3{kMargin};
        params.domainMax = hi + glm::vec3{kMargin};
        params.colliders = colliders_;
        params.absorbMask = absorbMask_;
        params.sprayMask = sprayMask_;
        params.waters = waters_;
        params.waterMask = waterMask_;
        constexpr float kFar = 1.0e9f;
        solver_.removeOutside({-kFar, killBelow_, -kFar}, params.domainMin + glm::vec3{kReach});
        const uint64_t frame = solver_.record(commands, params);
        recorded_.push_back(Recorded{.frame = frame, .sequence = sequence_, .dt = dt_, .emitted = emitted_,
                                     .emitMin = emitMin_, .emitMax = emitMax_, .emitSpeed = emitSpeed_});
        emitted_ = false;
        return frame;
    }

    void LiquidWorld::retire(const uint64_t frame) {
        if (frame == 0)
            return;
        uint64_t solverFrame = 0, surfaceFrame = 0;
        std::map<uint64_t, uint64_t> surfaceSequence;
        while (!pairs_.empty() && pairs_.front().frame <= frame) {
            const Pair &pair = pairs_.front();
            solverFrame = std::max(solverFrame, pair.solver);
            surfaceFrame = std::max(surfaceFrame, pair.surface);
            if (pair.surface != 0)
                surfaceSequence[pair.surface] = pair.sequence;
            pairs_.pop_front();
        }
        if (surfaceFrame != 0)
            surface_->retire(surfaceFrame);
        std::optional<SurfaceReport> surface = surface_->takeReport();
        if (surface)
            gatherSpills(*surface);
        std::optional<Report> report;
        if (solverFrame != 0) {
            solver_.retire(solverFrame);
            report = solver_.takeReport();
        }
        // YORK_FRAME_TIMING: once a second, what the last step's parts took.
        static const bool timed = std::getenv("YORK_FRAME_TIMING") != nullptr;
        if (timed && report) {
            static auto last = std::chrono::steady_clock::now();
            if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds{1}) {
                last = now;
                std::string line;
                for (const auto &[name, ms] : timings())
                    line += std::format(" | {} {:.2f}", name, ms);
                std::cerr << std::format("[liquid] dt {:.1f} ms substeps {} particles {} blocks {} colliders {} spray {} bound {}/{}{}\n",
                                         dt_ * 1000.0f, report->substeps, report->particles, report->activeBlocks,
                                         report->colliderImpulses.size(), report->sprayDrops, solver_.particleBound(),
                                         solver_.sprayBound(), line);
            }
        }
        if (!report) {
            if (surface) {
                LiquidResult result;
                result.solved = false;
                const auto found = surfaceSequence.find(surface->frame);
                result.sequence = found != surfaceSequence.end() ? found->second : sequence_;
                result.surface = std::move(surface);
                results_.push_back(std::move(result));
            }
            return;
        }
        LiquidResult result;
        result.surface = std::move(surface);
        for (const Recorded &entry : recorded_)
            if (entry.frame == report->frame)
                result.sequence = entry.sequence;
        if (report->hasBounds)
            known_ = std::pair{report->boundsMin, report->boundsMax};
        else
            known_.reset();
        // The bounds cover the spray too, which can outrun the bulk.
        knownSpeed_ = std::max(report->maxSpeed, report->sprayMaxSpeed);
        knownFrame_ = report->frame;
        while (!recorded_.empty() && recorded_.front().frame <= report->frame)
            recorded_.pop_front();
        result.report = std::move(*report);
        results_.push_back(std::move(result));
    }

    void LiquidWorld::step(const LiquidFrame &frame) {
        apply(frame);
        if (!due())
            return;
        uint64_t recorded = 0;
        context_.submitAndWait([&](const vk::CommandBuffer commands) { recorded = record(commands); });
        retire(recorded);
    }

    std::vector<LiquidResult> LiquidWorld::takeResults() {
        std::vector<LiquidResult> taken;
        taken.swap(results_);
        return taken;
    }
}
