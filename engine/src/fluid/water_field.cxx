#include "engine/fluid/water_field.hxx"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace york::engine::fluid {
    namespace {
        constexpr float kEps = 1.0e-6f;
    }

    WaterField::WaterField(const WaterFieldSettings &settings, std::vector<float> bed, const float level)
        : settings_{settings}, bed_{std::move(bed)} {
        if (settings_.nx < 2 || settings_.nz < 2 || settings_.cell <= 0.0f)
            throw std::invalid_argument("WaterField needs at least 2 x 2 cells of positive size");
        const std::size_t cells = static_cast<std::size_t>(settings_.nx) * static_cast<std::size_t>(settings_.nz);
        if (bed_.size() != cells) throw std::invalid_argument("WaterField bed must have nx * nz heights");
        volume_.assign(cells, 0);
        qx_.assign(static_cast<std::size_t>(settings_.nx + 1) * static_cast<std::size_t>(settings_.nz), 0.0f);
        qz_.assign(cells + static_cast<std::size_t>(settings_.nx), 0.0f);
        carryX_.assign(qx_.size(), 0.0f);
        carryZ_.assign(qz_.size(), 0.0f);
        source_.assign(cells, 0.0f);
        sourceCarry_.assign(cells, 0.0f);
        const double area = static_cast<double>(settings_.cell) * settings_.cell;
        for (std::size_t i = 0; i < cells; ++i) {
            const double depth = std::max(0.0, static_cast<double>(level) - static_cast<double>(bed_[i]));
            volume_[i] = static_cast<std::int64_t>(std::llround(depth * area / kUnit));
            initial_ += volume_[i];
        }
    }

    bool WaterField::covers(const float x, const float z) const noexcept {
        const float u = (x - settings_.origin.x) / settings_.cell, v = (z - settings_.origin.y) / settings_.cell;
        return u >= 0.0f && v >= 0.0f && u < static_cast<float>(settings_.nx) && v < static_cast<float>(settings_.nz);
    }

    void WaterField::setSource(const float x, const float z, const float flowRate) {
        if (!covers(x, z)) return;
        const int i = std::clamp(static_cast<int>((x - settings_.origin.x) / settings_.cell), 0, settings_.nx - 1);
        const int j = std::clamp(static_cast<int>((z - settings_.origin.y) / settings_.cell), 0, settings_.nz - 1);
        source_[static_cast<std::size_t>(cellIndex(i, j))] = flowRate;
    }

    void WaterField::setSideSource(const int side, const float flowRate) {
        const int count = side < 2 ? settings_.nz : settings_.nx;
        const float each = flowRate / static_cast<float>(count);
        for (int k = 0; k < count; ++k) {
            int i = 0, j = 0;
            switch (side) {
                case 0: i = 0; j = k; break;
                case 1: i = settings_.nx - 1; j = k; break;
                case 2: i = k; j = 0; break;
                default: i = k; j = settings_.nz - 1; break;
            }
            source_[static_cast<std::size_t>(cellIndex(i, j))] = each;
        }
    }

    void WaterField::advance(const float seconds) {
        pending_ += std::max(seconds, 0.0f);
        int guard = 0;
        while (pending_ >= kMaxStep && guard++ < 16) {
            pending_ -= kMaxStep;
            const float reach = std::sqrt(settings_.gravity * std::max(maxDepth(), 0.05f));
            const int sub = std::clamp(static_cast<int>(std::ceil(kMaxStep * (reach + 2.0f) / (0.35f * settings_.cell))), 1, 16);
            for (int k = 0; k < sub; ++k) step(kMaxStep / static_cast<float>(sub));
        }
        if (guard >= 16) pending_ = 0.0f; // a long stall: drop the backlog rather than spiral
    }

    void WaterField::step(const float dt) {
        const int nx = settings_.nx, nz = settings_.nz;
        const float g = settings_.gravity, cell = settings_.cell;
        const float n2 = settings_.manning * settings_.manning;
        const auto sector = [&](const bool openSide) { return openSide; };

        // Flow through one edge between a "low" side (cell a) and a "high"
        // side (cell b), either of which may be a ghost beyond an open side
        // (negative index): the new Q after acceleration and friction.
        const auto accelerate = [&](const float q, const float hLow, const float bLow, const float hHigh,
                                    const float bHigh) {
            const float sill = std::max(hLow, hHigh) - std::max(bLow, bHigh);
            if (sill < settings_.dryDepth) return 0.0f;
            float next = q + dt * g * sill * (hLow - hHigh);
            const float u = next / (sill * cell);
            next /= 1.0f + dt * g * n2 * std::abs(u) / std::pow(std::max(sill, 1.0e-3f), 4.0f / 3.0f);
            return next;
        };

        // X edges.
        for (int j = 0; j < nz; ++j)
            for (int i = 0; i <= nx; ++i) {
                float &q = qx_[static_cast<std::size_t>((nx + 1) * j + i)];
                const bool west = i == 0, east = i == nx;
                if ((west && !sector(settings_.open[0])) || (east && !sector(settings_.open[1]))) {
                    q = 0.0f;
                    continue;
                }
                const int ia = std::max(i - 1, 0), ib = std::min(i, nx - 1);
                const std::size_t a = static_cast<std::size_t>(cellIndex(ia, j)), b = static_cast<std::size_t>(cellIndex(ib, j));
                float hA = surface(static_cast<int>(a)), bA = bed_[a], hB = surface(static_cast<int>(b)), bB = bed_[b];
                if (west) { // ghost to the west continues the bed slope, same depth
                    const std::size_t next = static_cast<std::size_t>(cellIndex(std::min(1, nx - 1), j));
                    bA = 2.0f * bed_[b] - bed_[next];
                    hA = bA + depth(static_cast<int>(b));
                } else if (east) {
                    const std::size_t prev = static_cast<std::size_t>(cellIndex(std::max(nx - 2, 0), j));
                    bB = 2.0f * bed_[a] - bed_[prev];
                    hB = bB + depth(static_cast<int>(a));
                }
                q = accelerate(q, hA, bA, hB, bB);
            }
        // Z edges.
        for (int k = 0; k <= nz; ++k)
            for (int i = 0; i < nx; ++i) {
                float &q = qz_[static_cast<std::size_t>(nx * k + i)];
                const bool low = k == 0, high = k == nz;
                if ((low && !sector(settings_.open[2])) || (high && !sector(settings_.open[3]))) {
                    q = 0.0f;
                    continue;
                }
                const int ka = std::max(k - 1, 0), kb = std::min(k, nz - 1);
                const std::size_t a = static_cast<std::size_t>(cellIndex(i, ka)), b = static_cast<std::size_t>(cellIndex(i, kb));
                float hA = surface(static_cast<int>(a)), bA = bed_[a], hB = surface(static_cast<int>(b)), bB = bed_[b];
                if (low) {
                    const std::size_t next = static_cast<std::size_t>(cellIndex(i, std::min(1, nz - 1)));
                    bA = 2.0f * bed_[b] - bed_[next];
                    hA = bA + depth(static_cast<int>(b));
                } else if (high) {
                    const std::size_t prev = static_cast<std::size_t>(cellIndex(i, std::max(nz - 2, 0)));
                    bB = 2.0f * bed_[a] - bed_[prev];
                    hB = bB + depth(static_cast<int>(a));
                }
                q = accelerate(q, hA, bA, hB, bB);
            }

        // A cell gives away no more than it holds: scale each cell's outgoing
        // flows by held / total out.
        const std::size_t cells = volume_.size();
        std::vector<float> out(cells, 0.0f);
        const auto gather = [&](const int cellA, const int cellB, const float q) {
            if (q > 0.0f && cellA >= 0) out[static_cast<std::size_t>(cellA)] += q * dt;
            else if (q < 0.0f && cellB >= 0) out[static_cast<std::size_t>(cellB)] -= q * dt;
        };
        for (int j = 0; j < nz; ++j)
            for (int i = 0; i <= nx; ++i)
                gather(i > 0 ? cellIndex(i - 1, j) : -1, i < nx ? cellIndex(i, j) : -1, qx_[static_cast<std::size_t>((nx + 1) * j + i)]);
        for (int k = 0; k <= nz; ++k)
            for (int i = 0; i < nx; ++i)
                gather(k > 0 ? cellIndex(i, k - 1) : -1, k < nz ? cellIndex(i, k) : -1, qz_[static_cast<std::size_t>(nx * k + i)]);
        std::vector<float> keep(cells, 1.0f);
        for (std::size_t c = 0; c < cells; ++c) {
            const double held = static_cast<double>(volume_[c]) * kUnit;
            if (out[c] > held) keep[c] = static_cast<float>(held / std::max(static_cast<double>(out[c]), 1.0e-30));
        }

        // Move whole units.
        const auto transfer = [&](float &q, float &carry, const int cellA, const int cellB) {
            const int donor = q > 0.0f ? cellA : cellB;
            const int taker = q > 0.0f ? cellB : cellA;
            if (donor >= 0) q *= keep[static_cast<std::size_t>(donor)];
            const double wanted = static_cast<double>(std::abs(q)) * dt / kUnit + static_cast<double>(carry);
            std::int64_t moved = static_cast<std::int64_t>(std::floor(wanted));
            carry = static_cast<float>(wanted - static_cast<double>(moved));
            if (donor >= 0) {
                moved = std::min(moved, volume_[static_cast<std::size_t>(donor)]);
                volume_[static_cast<std::size_t>(donor)] -= moved;
            } else {
                ledger_ += moved; // from beyond an open side
            }
            if (taker >= 0) volume_[static_cast<std::size_t>(taker)] += moved;
            else ledger_ -= moved; // out through an open side
        };
        for (int j = 0; j < nz; ++j)
            for (int i = 0; i <= nx; ++i) {
                const std::size_t e = static_cast<std::size_t>((nx + 1) * j + i);
                if (qx_[e] != 0.0f) transfer(qx_[e], carryX_[e], i > 0 ? cellIndex(i - 1, j) : -1, i < nx ? cellIndex(i, j) : -1);
            }
        for (int k = 0; k <= nz; ++k)
            for (int i = 0; i < nx; ++i) {
                const std::size_t e = static_cast<std::size_t>(nx * k + i);
                if (qz_[e] != 0.0f) transfer(qz_[e], carryZ_[e], k > 0 ? cellIndex(i, k - 1) : -1, k < nz ? cellIndex(i, k) : -1);
            }

        // Sources and drains.
        for (std::size_t c = 0; c < cells; ++c) {
            if (source_[c] == 0.0f) continue;
            const double wanted = static_cast<double>(source_[c]) * dt / kUnit + static_cast<double>(sourceCarry_[c]);
            std::int64_t moved = static_cast<std::int64_t>(std::floor(wanted));
            sourceCarry_[c] = static_cast<float>(wanted - static_cast<double>(moved));
            moved = std::max(moved, -volume_[c]);
            volume_[c] += moved;
            ledger_ += moved;
        }
    }

    double WaterField::exchange(const float x, const float z, const double volume) {
        if (!covers(x, z)) return 0.0;
        const int i = std::clamp(static_cast<int>((x - settings_.origin.x) / settings_.cell), 0, settings_.nx - 1);
        const int j = std::clamp(static_cast<int>((z - settings_.origin.y) / settings_.cell), 0, settings_.nz - 1);
        std::int64_t units = static_cast<std::int64_t>(std::llround(volume / kUnit));
        std::int64_t &cell = volume_[static_cast<std::size_t>(cellIndex(i, j))];
        units = std::max(units, -cell);
        cell += units;
        ledger_ += units;
        return static_cast<double>(units) * kUnit;
    }

    double WaterField::volume() const noexcept {
        std::int64_t sum = 0;
        for (const std::int64_t v : volume_) sum += v;
        return static_cast<double>(sum) * kUnit;
    }

    float WaterField::maxDepth() const noexcept {
        std::int64_t most = 0;
        for (const std::int64_t v : volume_) most = std::max(most, v);
        return static_cast<float>(static_cast<double>(most) * kUnit / (static_cast<double>(settings_.cell) * settings_.cell));
    }

    float WaterField::depthOfCell(const int i, const int j) const noexcept {
        return depth(cellIndex(std::clamp(i, 0, settings_.nx - 1), std::clamp(j, 0, settings_.nz - 1)));
    }

    double WaterField::flowAcrossX(const int i) const noexcept {
        double sum = 0.0;
        for (int j = 0; j < settings_.nz; ++j) sum += qx_[static_cast<std::size_t>((settings_.nx + 1) * j + std::clamp(i, 0, settings_.nx))];
        return sum;
    }

    float WaterField::bedAt(const float x, const float z) const noexcept {
        const float u = std::clamp((x - settings_.origin.x) / settings_.cell - 0.5f, 0.0f, static_cast<float>(settings_.nx - 1));
        const float v = std::clamp((z - settings_.origin.y) / settings_.cell - 0.5f, 0.0f, static_cast<float>(settings_.nz - 1));
        const int i = std::min(static_cast<int>(u), settings_.nx - 2), j = std::min(static_cast<int>(v), settings_.nz - 2);
        const float fx = u - static_cast<float>(i), fz = v - static_cast<float>(j);
        const auto b = [&](const int a, const int c) { return bed_[static_cast<std::size_t>(cellIndex(a, c))]; };
        return (b(i, j) * (1 - fx) + b(i + 1, j) * fx) * (1 - fz) + (b(i, j + 1) * (1 - fx) + b(i + 1, j + 1) * fx) * fz;
    }

    float WaterField::depthAt(const float x, const float z) const noexcept {
        const float u = std::clamp((x - settings_.origin.x) / settings_.cell - 0.5f, 0.0f, static_cast<float>(settings_.nx - 1));
        const float v = std::clamp((z - settings_.origin.y) / settings_.cell - 0.5f, 0.0f, static_cast<float>(settings_.nz - 1));
        const int i = std::min(static_cast<int>(u), settings_.nx - 2), j = std::min(static_cast<int>(v), settings_.nz - 2);
        const float fx = u - static_cast<float>(i), fz = v - static_cast<float>(j);
        const auto d = [&](const int a, const int c) { return depth(cellIndex(a, c)); };
        return (d(i, j) * (1 - fx) + d(i + 1, j) * fx) * (1 - fz) + (d(i, j + 1) * (1 - fx) + d(i + 1, j + 1) * fx) * fz;
    }

    float WaterField::levelAt(const float x, const float z) const noexcept {
        const float u = std::clamp((x - settings_.origin.x) / settings_.cell - 0.5f, 0.0f, static_cast<float>(settings_.nx - 1));
        const float v = std::clamp((z - settings_.origin.y) / settings_.cell - 0.5f, 0.0f, static_cast<float>(settings_.nz - 1));
        const int i = std::min(static_cast<int>(u), settings_.nx - 2), j = std::min(static_cast<int>(v), settings_.nz - 2);
        const float fx = u - static_cast<float>(i), fz = v - static_cast<float>(j);
        float sum = 0.0f, weight = 0.0f;
        for (int dj = 0; dj <= 1; ++dj)
            for (int di = 0; di <= 1; ++di) {
                const int index = cellIndex(i + di, j + dj);
                if (depth(index) < settings_.dryDepth) continue;
                const float w = (di ? fx : 1.0f - fx) * (dj ? fz : 1.0f - fz);
                sum += w * surface(index);
                weight += w;
            }
        return weight > kEps ? sum / weight : bedAt(x, z);
    }

    glm::vec2 WaterField::velocityAt(const float x, const float z) const noexcept {
        const float u = std::clamp((x - settings_.origin.x) / settings_.cell - 0.5f, 0.0f, static_cast<float>(settings_.nx - 1));
        const float v = std::clamp((z - settings_.origin.y) / settings_.cell - 0.5f, 0.0f, static_cast<float>(settings_.nz - 1));
        const int i = std::min(static_cast<int>(u), settings_.nx - 2), j = std::min(static_cast<int>(v), settings_.nz - 2);
        const float fx = u - static_cast<float>(i), fz = v - static_cast<float>(j);
        const int nx = settings_.nx;
        glm::vec2 sum{0.0f};
        float weight = 0.0f;
        for (int dj = 0; dj <= 1; ++dj)
            for (int di = 0; di <= 1; ++di) {
                const int ci = i + di, cj = j + dj;
                const float h = depth(cellIndex(ci, cj));
                if (h < settings_.dryDepth) continue;
                const float qxMean = 0.5f * (qx_[static_cast<std::size_t>((nx + 1) * cj + ci)] + qx_[static_cast<std::size_t>((nx + 1) * cj + ci + 1)]);
                const float qzMean = 0.5f * (qz_[static_cast<std::size_t>(nx * cj + ci)] + qz_[static_cast<std::size_t>(nx * (cj + 1) + ci)]);
                const float w = (di ? fx : 1.0f - fx) * (dj ? fz : 1.0f - fz);
                sum += w * glm::vec2{qxMean, qzMean} / (h * settings_.cell);
                weight += w;
            }
        return weight > kEps ? sum / weight : glm::vec2{0.0f};
    }
}
