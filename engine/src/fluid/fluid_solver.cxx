#include "engine/fluid/fluid_solver.hxx"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <type_traits>

// PBF reference: Macklin & Müller, "Position Based Fluids" (2013). Density is a
// hard constraint relaxed a few times per step; velocity is read back from the
// corrected positions, then smoothed (XSPH) and beaded (an artificial pressure
// term that also fixes tensile instability). Kernels are the usual poly6 for
// density and spiky gradient for its derivative.
namespace york::engine::fluid {
    namespace {
        constexpr float kPi = 3.14159265358979323846f;

        // Kernel normalisation depends only on h, so compute it once per step and
        // pass it in: std::pow in the inner neighbour loop costs millions of calls.
        struct Kernels {
            float h, h2, poly6Coeff, spikyCoeff;
            explicit Kernels(const float h_)
                : h(h_), h2(h_ * h_),
                  poly6Coeff(315.0f / (64.0f * kPi * std::pow(h_, 9.0f))),
                  spikyCoeff(-45.0f / (kPi * std::pow(h_, 6.0f))) {}
        };

        // poly6 density kernel, W(r,h) for 0 <= r <= h, zero beyond.
        float poly6(const float r2, const Kernels &k) {
            if (r2 >= k.h2) return 0.0f;
            const float d = k.h2 - r2;
            return k.poly6Coeff * d * d * d;
        }

        // Gradient of the spiky kernel, pointing along rVec (from j to i).
        glm::vec3 spikyGrad(const glm::vec3 rVec, const float r, const Kernels &k) {
            if (r <= 1e-6f || r >= k.h) return glm::vec3{0.0f};
            const float f = k.spikyCoeff * (k.h - r) * (k.h - r);
            return (f / r) * rVec;
        }

        // Hash an integer cell into [0, buckets). buckets is a power of two.
        std::int32_t cellBucket(const glm::ivec3 c, const std::int32_t buckets) {
            const std::uint32_t h = (static_cast<std::uint32_t>(c.x) * 73856093u)
                                  ^ (static_cast<std::uint32_t>(c.y) * 19349663u)
                                  ^ (static_cast<std::uint32_t>(c.z) * 83492791u);
            return static_cast<std::int32_t>(h & static_cast<std::uint32_t>(buckets - 1));
        }

        glm::ivec3 cellOf(const glm::vec3 p, const float h) {
            return glm::ivec3(glm::floor(p / h));
        }

        // The density a particle reads when the fluid is at rest: a regular
        // lattice at `spacing`, summed with poly6. Using this as rho0 makes the
        // constraint self-consistent for any h/spacing/mass, instead of trusting
        // a hand-set number whose scale rarely matches the kernel.
        float sampleRestDensity(const Kernels &k, const float spacing, const float mass) {
            const int reach = static_cast<int>(std::ceil(k.h / spacing));
            float rho = 0.0f;
            for (int z = -reach; z <= reach; ++z)
                for (int y = -reach; y <= reach; ++y)
                    for (int x = -reach; x <= reach; ++x) {
                        const glm::vec3 r = glm::vec3{x, y, z} * spacing;
                        rho += mass * poly6(glm::dot(r, r), k);
                    }
            return rho;
        }
    }

    FluidSolver::FluidSolver(FluidSettings settings, FluidMaterial material)
        : settings_(settings), material_(material) {}

    bool FluidSolver::addParticle(const glm::vec3 position, const glm::vec3 velocity) {
        if (positions_.size() >= settings_.maxParticles) return false;
        positions_.push_back(position);
        velocities_.push_back(velocity);
        ages_.push_back(0.0f);
        touching_.push_back(0);
        return true;
    }

    std::size_t FluidSolver::emit(const EmitBox &box) {
        // Rest spacing is ~1.3 particle radii apart so neighbours overlap into a
        // continuous body rather than a loose gas.
        const float spacing = std::max(settings_.particleRadius * 1.3f, 1e-4f);
        const glm::vec3 extent = glm::max(box.max - box.min, glm::vec3{0.0f});
        const auto nx = static_cast<int>(extent.x / spacing) + 1;
        const auto ny = static_cast<int>(extent.y / spacing) + 1;
        const auto nz = static_cast<int>(extent.z / spacing) + 1;
        std::size_t added = 0;
        for (int z = 0; z < nz; ++z)
            for (int y = 0; y < ny; ++y)
                for (int x = 0; x < nx; ++x) {
                    const glm::vec3 p = box.min + glm::vec3{x, y, z} * spacing;
                    if (!addParticle(p, box.velocity)) return added;
                    ++added;
                }
        return added;
    }

    void FluidSolver::clear() {
        positions_.clear();
        velocities_.clear();
        densities_.clear();
        ages_.clear();
        touching_.clear();
        impacts_.clear();
        deposits_.clear();
    }

    std::optional<SurfaceHit> FluidSolver::querySolids(const glm::vec3 center, const float radius) const {
        std::optional<SurfaceHit> best;
        if (groundEnabled_) {
            const float depth = (groundHeight_ + radius) - center.y;
            if (depth > 0.0f) best = SurfaceHit{.normal = {0.0f, 1.0f, 0.0f}, .depth = depth, .fixed = true};
        }
        if (collide_) {
            if (auto hit = collide_(center, radius)) {
                if (!best || hit->depth > best->depth) best = hit;
            }
        }
        return best;
    }

    void FluidSolver::buildGrid() {
        const float h = settings_.smoothingRadius;
        const auto n = static_cast<std::uint32_t>(predicted_.size());

        // Power-of-two bucket count, comfortably larger than the particle count
        // so collisions stay rare. Fixed size: coordinates never size the table.
        std::int32_t buckets = 1024;
        while (static_cast<std::uint32_t>(buckets) < n * 2u) buckets <<= 1;
        bucketCount_ = buckets;

        cells_.resize(n);
        for (std::uint32_t i = 0; i < n; ++i) cells_[i] = cellOf(predicted_[i], h);

        // Counting sort into hash buckets; stable in particle-index order, so
        // neighbour iteration is deterministic.
        cellStart_.assign(static_cast<std::size_t>(buckets) + 1, 0);
        for (std::uint32_t i = 0; i < n; ++i)
            ++cellStart_[static_cast<std::size_t>(cellBucket(cells_[i], buckets)) + 1];
        for (std::size_t c = 1; c < cellStart_.size(); ++c) cellStart_[c] += cellStart_[c - 1];
        cellEntries_.assign(n, 0);
        std::vector<std::int32_t> cursor(cellStart_.begin(), cellStart_.end() - 1);
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::int32_t b = cellBucket(cells_[i], buckets);
            cellEntries_[static_cast<std::size_t>(cursor[static_cast<std::size_t>(b)]++)] = static_cast<std::int32_t>(i);
        }
    }

    void FluidSolver::buildNeighbours() {
        const float h = settings_.smoothingRadius;
        const float h2 = h * h;
        const auto n = predicted_.size();
        // Every particle within h of i (never i itself), in a fixed order.
        // Particles are sorted by cell (sortByCell), so a run of them shares
        // its cell: the 27 bucket ranges round it are looked up once per run.
        struct Ranges {
            glm::ivec3 cell{std::numeric_limits<int>::min()};
            std::array<std::int32_t, 27> begin{}, end{};
            std::array<glm::ivec3, 27> cells{};
        };
        const auto lookup = [this](Ranges &ranges, const glm::ivec3 base) {
            if (ranges.cell == base) return;
            ranges.cell = base;
            int slot = 0;
            for (int dz = -1; dz <= 1; ++dz)
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx, ++slot) {
                        const glm::ivec3 c = base + glm::ivec3{dx, dy, dz};
                        const auto b = static_cast<std::size_t>(cellBucket(c, bucketCount_));
                        ranges.cells[slot] = c;
                        ranges.begin[slot] = cellStart_[b];
                        ranges.end[slot] = cellStart_[b + 1];
                    }
        };
        const auto visit = [this, h2](const Ranges &ranges, const std::size_t i, auto &&found) {
            const glm::vec3 p = predicted_[i];
            for (int slot = 0; slot < 27; ++slot) {
                const glm::ivec3 c = ranges.cells[slot];
                for (std::int32_t e = ranges.begin[slot]; e < ranges.end[slot]; ++e) {
                    const auto j = static_cast<std::size_t>(cellEntries_[static_cast<std::size_t>(e)]);
                    // The bucket may hold other cells that hashed to it;
                    // keep only true neighbours of i, and never self.
                    if (j == i || cells_[j] != c) continue;
                    const glm::vec3 d = p - predicted_[j];
                    if (glm::dot(d, d) < h2) found(j);
                }
            }
        };
        neighbourStart_.assign(n + 1, 0);
        if (!parallel_ || n < 512) {
            // One pass on one thread.
            neighbourList_.clear();
            Ranges ranges;
            for (std::size_t i = 0; i < n; ++i) {
                neighbourStart_[i] = static_cast<std::int32_t>(neighbourList_.size());
                lookup(ranges, cells_[i]);
                visit(ranges, i, [this](const std::size_t j) { neighbourList_.push_back(static_cast<std::int32_t>(j)); });
            }
            neighbourStart_[n] = static_cast<std::int32_t>(neighbourList_.size());
            return;
        }
        // In parallel, two passes: count each list, lay the lists out, then
        // fill each in place.
        parallel_(n, [&](const std::size_t from, const std::size_t to) {
            Ranges ranges;
            for (std::size_t i = from; i < to; ++i) {
                lookup(ranges, cells_[i]);
                std::int32_t count = 0;
                visit(ranges, i, [&count](std::size_t) { ++count; });
                neighbourStart_[i + 1] = count;
            }
        });
        for (std::size_t i = 0; i < n; ++i) neighbourStart_[i + 1] += neighbourStart_[i];
        neighbourList_.resize(static_cast<std::size_t>(neighbourStart_[n]));
        parallel_(n, [&](const std::size_t from, const std::size_t to) {
            Ranges ranges;
            for (std::size_t i = from; i < to; ++i) {
                lookup(ranges, cells_[i]);
                auto at = static_cast<std::size_t>(neighbourStart_[i]);
                visit(ranges, i, [this, &at](const std::size_t j) { neighbourList_[at++] = static_cast<std::int32_t>(j); });
            }
        });
    }

    void FluidSolver::step(const float dt) {
        impacts_.clear();
        deposits_.clear();
        if (dt <= 0.0f) return;
        // Cap the per-substep dt so a dropped frame cannot blow up the constraint.
        const float maxDt = 1.0f / 120.0f;
        int steps = std::max(1, static_cast<int>(std::ceil(dt / maxDt)));
        steps = std::min(steps, 8);
        const float sub = dt / static_cast<float>(steps);
        for (int s = 0; s < steps; ++s) substep(sub);
    }

    template <class Body>
    void FluidSolver::forEach(const std::size_t count, Body &&body) const {
        // Small sets are not worth waking threads for.
        if (!parallel_ || count < 512) {
            for (std::size_t i = 0; i < count; ++i) body(i);
            return;
        }
        parallel_(count, [&body](const std::size_t begin, const std::size_t end) {
            for (std::size_t i = begin; i < end; ++i) body(i);
        });
    }

    void FluidSolver::sortByCell() {
        // Particles in grid order, so a particle's neighbours sit next to it in
        // memory: the neighbour loops below read them from cache, not all over
        // the arrays. cellEntries_ is already that order (a stable counting sort).
        const std::size_t n = positions_.size();
        const auto permute = [this, n](auto &values) {
            using Value = typename std::decay_t<decltype(values)>::value_type;
            std::vector<Value> &scratch = scratchOf<Value>();
            scratch.resize(n);
            for (std::size_t k = 0; k < n; ++k) scratch[k] = values[static_cast<std::size_t>(cellEntries_[k])];
            values.swap(scratch);
        };
        permute(positions_);
        permute(velocities_);
        permute(predicted_);
        permute(ages_);
        permute(touching_);
        permute(cells_);
        for (std::size_t k = 0; k < n; ++k) cellEntries_[k] = static_cast<std::int32_t>(k);
    }

    void FluidSolver::substep(const float dt) {
        const auto n = positions_.size();
        if (n == 0) return;
        const float h = settings_.smoothingRadius;
        const Kernels k(h);
        const float mass = material_.particleMass;
        const float eps = settings_.relaxation;
        // Reference density consistent with this kernel and rest spacing (see
        // sampleRestDensity); the material's restDensity is kept for the render
        // tier and buoyancy, not for the geometric constraint.
        const float spacing = std::max(settings_.particleRadius * 1.3f, 1e-4f);
        const float rho0 = sampleRestDensity(k, spacing, mass);

        predicted_.resize(n);
        deltas_.assign(n, glm::vec3{0.0f});
        densities_.assign(n, 0.0f);
        lambdas_.assign(n, 0.0f);

        // Apply gravity, predict, clamp speed.
        forEach(n, [&](const std::size_t i) {
            glm::vec3 v = velocities_[i] + settings_.gravity * dt;
            const float sp = glm::length(v);
            if (sp > settings_.maxSpeed) v *= settings_.maxSpeed / sp;
            predicted_[i] = positions_[i] + v * dt;
        });

        // Nothing between particles to solve (spray, rain: no density
        // relaxations, viscosity or cohesion): each flies on its own, and
        // the neighbour search, the bulk of a step, is skipped.
        const bool interacting = settings_.solverIterations > 0 || material_.viscosity > 0.0f || material_.cohesion > 0.0f;
        if (interacting) {
            buildGrid();
            sortByCell();
            buildNeighbours();
        }
        const float selfDensity = mass * poly6(0.0f, k);

        // Where the density solve starts from, to bound how far it moves a
        // particle in one step (below).
        start_.assign(predicted_.begin(), predicted_.end());

        // Two particles closer than 1.1 radii are pushed apart directly (half
        // the shortfall each), so they can never clump onto one point however
        // they were emitted or squeezed.
        const float apart = settings_.particleRadius * 1.1f;
        // Cap a single correction to a fraction of the rest spacing: large
        // enough to relax a pathological overlap over a few iterations, small
        // enough that the constraint never injects energy and explodes.
        const float maxDelta = 0.25f * spacing;
        for (unsigned iter = 0; interacting && iter < settings_.solverIterations; ++iter) {
            // Densities and lambdas.
            forEach(n, [&](const std::size_t i) {
                float rho = selfDensity;
                glm::vec3 gradI{0.0f};
                float sumGrad2 = 0.0f;
                const std::int32_t begin = neighbourStart_[i];
                const std::int32_t end = neighbourStart_[i + 1];
                for (std::int32_t e = begin; e < end; ++e) {
                    const auto j = static_cast<std::size_t>(neighbourList_[static_cast<std::size_t>(e)]);
                    const glm::vec3 r = predicted_[i] - predicted_[j];
                    const float r2 = glm::dot(r, r);
                    rho += mass * poly6(r2, k);
                    const glm::vec3 grad = spikyGrad(r, std::sqrt(r2), k) / rho0;
                    gradI += grad;
                    sumGrad2 += glm::dot(grad, grad);
                }
                densities_[i] = rho;
                // Resist compression only: an under-full particle at the free
                // surface reads rho < rho0, and a negative (tensile) pressure
                // there would yank surface particles around and never settle.
                // Surface tension is the cohesion term below, not this.
                const float c = std::max(0.0f, rho / rho0 - 1.0f);
                const float denom = sumGrad2 + glm::dot(gradI, gradI) + eps;
                lambdas_[i] = -c / denom;
            });
            // Position deltas from neighbour lambdas, plus the separation.
            // (No s_corr: with the constraint compression-only it is an
            // unbalanced repulsion that blows the surface apart. Cohesion is
            // its own attraction, after the solve.)
            forEach(n, [&](const std::size_t i) {
                glm::vec3 dp{0.0f};
                glm::vec3 separate{0.0f};
                const std::int32_t begin = neighbourStart_[i];
                const std::int32_t end = neighbourStart_[i + 1];
                for (std::int32_t e = begin; e < end; ++e) {
                    const auto j = static_cast<std::size_t>(neighbourList_[static_cast<std::size_t>(e)]);
                    const glm::vec3 r = predicted_[i] - predicted_[j];
                    const float rl = std::sqrt(glm::dot(r, r));
                    dp += (lambdas_[i] + lambdas_[j]) * spikyGrad(r, rl, k);
                    if (rl < apart) {
                        // Coincident: a fixed direction by index, the same
                        // every run, opposite for the pair.
                        const glm::vec3 away = rl > 1e-7f ? r / rl
                            : glm::normalize(glm::vec3{(i < j) ? 1.0f : -1.0f, ((i ^ j) & 1u) ? 0.5f : -0.5f, 0.25f});
                        separate += away * (0.5f * (apart - rl));
                    }
                }
                glm::vec3 delta = dp / rho0 + separate;
                const float dl = glm::length(delta);
                if (dl > maxDelta) delta *= maxDelta / dl;
                deltas_[i] = delta;
            });
            forEach(n, [&](const std::size_t i) { predicted_[i] += deltas_[i]; });
        }

        // However packed it starts (a spurt emitted from one point), the
        // density solve adds at most maxCorrectionSpeed of motion to a
        // particle per step (and never more than half a spacing): an over-full
        // blob then expands at a liquid's pace instead of the corrections
        // turning into explosive velocity. Bounded as a speed, not a
        // distance, so a finer substep does not make it more violent.
        const float maxTotal = std::min(0.5f * spacing, settings_.maxCorrectionSpeed * dt);
        // Resolve solids once, after the density iterations. Projecting every
        // iteration and then reading velocity back from it pumps energy into a
        // resting pool; doing it once keeps the contact clean. A particle
        // arriving on a solid (not already on it) is an impact, at the speed
        // it was going into the surface; each particle notes its own, and
        // they are gathered in particle order after.
        arrived_.assign(n, 0);
        arrivals_.resize(n);
        const bool depositing = settings_.depositOnContact;
        leaves_.assign(n, 0);
        leaving_.resize(n);
        // On a fixed solid it leaves for the surface layer, with the motion
        // it brought there.
        const auto leave = [&](const std::size_t i, const SurfaceHit &hit, const glm::vec3 velocity) {
            if (!depositing || !hit.fixed || leaves_[i] != 0) return;
            leaves_[i] = 1;
            leaving_[i] = {predicted_[i] - hit.normal * (settings_.particleRadius - hit.depth), hit.normal, velocity, hit.body};
        };
        forEach(n, [&](const std::size_t i) {
            const glm::vec3 moved = predicted_[i] - start_[i];
            const float ml = glm::length(moved);
            if (ml > maxTotal) predicted_[i] = start_[i] + moved * (maxTotal / ml);
            if (auto hit = querySolids(predicted_[i], settings_.particleRadius)) {
                if (touching_[i] == 0) {
                    const glm::vec3 incoming = (predicted_[i] - positions_[i]) / dt - hit->velocity;
                    const float into = -glm::dot(incoming, hit->normal);
                    if (into >= settings_.impactSpeed) {
                        arrivals_[i] = {predicted_[i] - hit->normal * (settings_.particleRadius - hit->depth),
                                        hit->normal, incoming, into, hit->body};
                        arrived_[i] = 1;
                    }
                    // Counted once: on the surface from here until it leaves.
                    touching_[i] = 1;
                }
                leave(i, *hit, (predicted_[i] - positions_[i]) / dt);
                predicted_[i] += hit->normal * hit->depth;
            }
            // Read back velocity.
            velocities_[i] = (predicted_[i] - positions_[i]) / dt;
        });
        for (std::size_t i = 0; i < n; ++i)
            if (arrived_[i] != 0) impacts_.push_back(arrivals_[i]);

        // XSPH viscosity (a smoother, thicker flow) and cohesion, in one pass
        // over the neighbours: each particle is drawn toward the centre of
        // its neighbours. Inside the liquid that centre is the particle itself
        // and nothing happens; at the surface, and between drops, it pulls
        // them together, so drops bead and a stream holds. Spring-like at a
        // rate well below the step's, and damped by drag and XSPH.
        const bool viscous = material_.viscosity > 0.0f;
        const bool cohesive = material_.cohesion > 0.0f;
        if (interacting && (viscous || cohesive)) {
            constexpr float kCohesionRate = 2000.0f; // 1/s^2 at cohesion 1
            const float pull = material_.cohesion * kCohesionRate * dt;
            const float blend = material_.viscosity * (mass / rho0);
            const float self = poly6(0.0f, k);
            smoothed_.resize(n);
            forEach(n, [&](const std::size_t i) {
                glm::vec3 acc{0.0f};
                glm::vec3 centre{0.0f};
                float weight = 0.0f;
                const std::int32_t begin = neighbourStart_[i];
                const std::int32_t end = neighbourStart_[i + 1];
                for (std::int32_t e = begin; e < end; ++e) {
                    const auto j = static_cast<std::size_t>(neighbourList_[static_cast<std::size_t>(e)]);
                    const glm::vec3 r = predicted_[i] - predicted_[j];
                    const float w = poly6(glm::dot(r, r), k);
                    acc += (velocities_[j] - velocities_[i]) * w;
                    centre += predicted_[j] * w;
                    weight += w;
                }
                glm::vec3 v = velocities_[i];
                if (viscous) v += blend * acc;
                // Self counts at full weight, so a particle among evenly
                // spread neighbours sits at the centre.
                if (cohesive && weight > 1e-12f)
                    v += ((centre + predicted_[i] * self) / (weight + self) - predicted_[i]) * pull;
                smoothed_[i] = v;
            });
            velocities_.swap(smoothed_);
        }

        // Linear drag dissipates the residual churn a constraint solver leaves
        // in a deep pool and stands in for air/medium resistance on droplets.
        // Then commit, applying contact response (restitution, friction,
        // adhesion) on solids, relative to the solid's own motion so a moving
        // surface carries what is on it.
        const float keep = material_.drag > 0.0f ? 1.0f / (1.0f + material_.drag * dt) : 1.0f;
        // Just short of touching still counts as on the surface: a drop
        // sitting on a face is not re-reported every time it lifts a hair.
        const float probe = settings_.particleRadius * 1.15f;
        forEach(n, [&](const std::size_t i) {
            velocities_[i] *= keep;
            positions_[i] = predicted_[i];
            ages_[i] += dt;
            if (auto hit = querySolids(positions_[i], probe)) {
                if (depositing && hit->fixed && leaves_[i] == 0) {
                    leaves_[i] = 1;
                    leaving_[i] = {positions_[i] - hit->normal * (probe - hit->depth), hit->normal, velocities_[i], hit->body};
                }
                positions_[i] += hit->normal * std::max(0.0f, hit->depth - (probe - settings_.particleRadius));
                const glm::vec3 relative = velocities_[i] - hit->velocity;
                const float vn = glm::dot(relative, hit->normal);
                const glm::vec3 normalV = vn * hit->normal;
                const glm::vec3 tangentV = relative - normalV;
                // Tangential friction applies whenever touching, so a particle
                // resting on the floor loses its slide; the normal term
                // bounces (or kills) velocity heading into the surface, and
                // adhesion holds back what would pull it off.
                const glm::vec3 reflected = vn < 0.0f ? -normalV * material_.restitution
                                                      : normalV * (1.0f - material_.adhesion);
                velocities_[i] = hit->velocity + tangentV * (1.0f - material_.friction) + reflected;
                touching_[i] = 1;
            } else {
                touching_[i] = 0;
            }
        });
        if (depositing)
            for (std::size_t i = 0; i < n; ++i)
                if (leaves_[i] != 0) deposits_.push_back(leaving_[i]);

        reap();
    }

    void FluidSolver::reap() {
        const float kill = settings_.killBelowY;
        const float lifetime = settings_.lifetime;
        const bool killTouching = settings_.killOnImpact;
        const bool deposited = settings_.depositOnContact && leaves_.size() == positions_.size();
        std::size_t w = 0;
        for (std::size_t r = 0; r < positions_.size(); ++r) {
            if (positions_[r].y < kill || (lifetime > 0.0f && ages_[r] >= lifetime)) continue;
            if (killTouching && touching_[r] != 0) continue;
            if (deposited && leaves_[r] != 0) continue;
            positions_[w] = positions_[r];
            velocities_[w] = velocities_[r];
            ages_[w] = ages_[r];
            touching_[w] = touching_[r];
            if (w < densities_.size() && r < densities_.size()) densities_[w] = densities_[r];
            ++w;
        }
        positions_.resize(w);
        velocities_.resize(w);
        ages_.resize(w);
        touching_.resize(w);
        if (densities_.size() > w) densities_.resize(w);
    }

    float FluidSolver::minSpacing() const {
        const auto n = positions_.size();
        float best = std::numeric_limits<float>::max();
        for (std::size_t i = 0; i < n; ++i)
            for (std::size_t j = i + 1; j < n; ++j)
                best = std::min(best, glm::length(positions_[i] - positions_[j]));
        return n < 2 ? 0.0f : best;
    }
}
