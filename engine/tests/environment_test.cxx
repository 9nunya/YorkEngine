#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <glm/gtc/constants.hpp>

#include "engine/core/world/world.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/environment.hxx"
#include "engine/render/effect_instances.hxx"
#include "engine/render/environment_instances.hxx"
#include "engine/scripting/luau_runtime.hxx"

namespace {
    using namespace york;
    using namespace york::engine;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }
    bool near(const float a, const float b, const float epsilon = 1.0e-3f) { return std::abs(a - b) <= epsilon; }
    std::string str(const glm::vec3 &v) {
        return "(" + std::to_string(v.x) + ", " + std::to_string(v.y) + ", " + std::to_string(v.z) + ")";
    }
    float elevation(const glm::vec3 &direction) { return glm::degrees(std::asin(direction.y)); }

    void testSunPath() {
        // Equinox (declination ~0) on the equator: overhead at noon, rising
        // due east (+X) at 6, setting due west (-X) at 18, under foot at midnight.
        const float equinox = 81.0f;
        const glm::vec3 noon = sunPathDirection(12.0f, 0.0f, equinox);
        check(elevation(noon) > 89.0f, "equatorial equinox noon sun is overhead, got " + str(noon));
        const glm::vec3 sunrise = sunPathDirection(6.0f, 0.0f, equinox);
        check(std::abs(elevation(sunrise)) < 1.0f && sunrise.x > 0.99f, "the sun rises in the east (+X), got " + str(sunrise));
        const glm::vec3 sunset = sunPathDirection(18.0f, 0.0f, equinox);
        check(std::abs(elevation(sunset)) < 1.0f && sunset.x < -0.99f, "the sun sets in the west (-X), got " + str(sunset));
        check(elevation(sunPathDirection(0.0f, 0.0f, equinox)) < -89.0f, "the midnight sun is under foot");

        // 41.7 N on the summer solstice: noon elevation 90 - 41.7 + 23.44,
        // standing toward the south (+Z).
        const glm::vec3 summer = sunPathDirection(12.0f, 41.7f, 172.0f);
        check(near(elevation(summer), 71.74f, 0.3f), "solstice noon elevation at 41.7N, got " +
                                                         std::to_string(elevation(summer)));
        check(summer.z > 0.0f, "the northern noon sun is to the south (+Z)");
        const glm::vec3 winter = sunPathDirection(12.0f, 41.7f, 355.0f);
        check(near(elevation(winter), 90.0f - 41.7f - 23.44f, 0.3f), "winter solstice noon elevation");
    }

    void testTransmittance() {
        const glm::vec3 zenith = atmosphericTransmittance({0, 1, 0}, 1.0f, 1.0f);
        const glm::vec3 low = atmosphericTransmittance(glm::normalize(glm::vec3{1, 0.02f, 0}), 1.0f, 1.0f);
        std::cout << "transmittance zenith " << str(zenith) << "  horizon " << str(low) << '\n';
        check(zenith.r > 0.8f && zenith.b > 0.5f && zenith.b < zenith.r, "a high sun is bright and only slightly yellow");
        check(low.r > low.b * 3.0f, "a low sun is red");
        check(low.g < zenith.g * 0.5f, "a low sun is dimmer");
        check(atmosphericTransmittance(glm::normalize(glm::vec3{1, -0.2f, 0}), 1.0f, 1.0f) == glm::vec3{0.0f},
              "the planet blocks a sun below the horizon");
        const glm::vec3 hazy = atmosphericTransmittance(glm::normalize(glm::vec3{1, 0.2f, 0}), 1.0f, 8.0f);
        check(hazy.g < atmosphericTransmittance(glm::normalize(glm::vec3{1, 0.2f, 0}), 1.0f, 1.0f).g, "haze dims the sun");
    }

    void testEnvironment() {
        World world;
        Environment environment{world};
        std::vector<types::Light> lights{types::Light{}};
        render::SkySettings sky;
        check(!environment.apply(sky, lights) && lights.size() == 1, "without a Sky nothing changes");

        auto &skyInstance = static_cast<SkyInstance &>(world.addChild(std::make_unique<SkyInstance>()));
        auto &air = static_cast<AtmosphereInstance &>(world.addChild(std::make_unique<AtmosphereInstance>()));
        air.setFogDensity(0.02f);
        auto &bloom = static_cast<BloomEffectInstance &>(world.addChild(std::make_unique<BloomEffectInstance>()));
        bloom.setIntensity(0.3f);
        render::PostProcessSettings post;
        environment.applyPost(post);
        check(near(post.bloomIntensity, 0.3f), "edited bloom reaches render settings");
        bloom.setEnabled(false);
        post = {};
        environment.applyPost(post);
        check(!near(post.bloomIntensity, 0.3f), "disabled bloom is not applied");
        auto &clouds = static_cast<CloudsInstance &>(world.addChild(std::make_unique<CloudsInstance>()));
        clouds.setCover(0.7f);
        skyInstance.setClockTime(12.0f);
        check(environment.apply(sky, lights), "a Sky turns the sky on");
        check(sky.enabled && sky.clouds && near(sky.cloudCover, 0.7f) && near(sky.fogDensity, 0.02f),
              "sky, fog and clouds reach render settings");
        check(lights.size() == 2 && lights.front().castsShadows, "the sun light comes first and casts shadows");
        check(lights.front().intensity > 2.5f && sky.starIntensity == 0.0f, "midday: full sun, no stars");

        skyInstance.setClockTime(0.0f);
        lights = {};
        environment.apply(sky, lights);
        check(sky.starIntensity > 0.9f, "midnight: stars out");
        check(near(glm::dot(lights.front().directionToLight, sky.moonDirection), 1.0f), "the moon lights the night");
        check(lights.front().intensity > 0.0f && lights.front().intensity < 0.2f, "moonlight is dim");
        check(lights.front().color.b > lights.front().color.r, "moonlight is bluish");

        // The day clock: a 2-minute day advances 12 h in 60 s.
        skyInstance.setDayLength(2.0f);
        environment.update(60.0f);
        check(near(skyInstance.clockTime(), 12.0f, 1.0e-2f), "DayLength advances ClockTime, got " +
                                                                 std::to_string(skyInstance.clockTime()));
        // Wind carries the clouds.
        world.setGlobalWind({10.0f, 0.0f, 0.0f});
        render::SkySettings before;
        environment.apply(before, lights);
        environment.update(2.0f);
        environment.apply(sky, lights);
        // The offset wraps by a whole tiling period; compare modulo it.
        const float period = Environment::kCloudOffsetPeriod;
        const float moved = std::fmod(sky.cloudOffset.x - before.cloudOffset.x + 1.5f * period, period) - 0.5f * period;
        check(near(moved, -20.0f, 0.05f), "clouds drift with the wind, moved " + std::to_string(moved));
    }

    void testReflectionAndLuau() {
        for (const char *name : {"Sky", "Atmosphere", "Clouds"})
            check(reflection::Registry::instance().create(name) != nullptr, std::string{name} + " is creatable");
        World world;
        LuauRuntime runtime{world, std::chrono::milliseconds{500}};
        const std::string result = runtime.execute(R"lua(
            local sky = Instance.new("Sky")
            sky.ClockTime = 18.5
            sky.GeographicLatitude = 60
            sky.Parent = game.World
            assert(math.abs(sky.ClockTime - 18.5) < 1e-4, sky.ClockTime)
            assert(not pcall(function() sky.GeographicLatitude = 120 end))
            local fog = Instance.new("Atmosphere")
            fog.FogDensity = 0.02
            fog.FogColor = Color3.new(0.8, 0.85, 0.9)
            fog.Parent = game.World
            local clouds = Instance.new("Clouds")
            clouds.Cover = 0.3
            clouds.Enabled = false
            assert(clouds.Enabled == false)
            game.World.GlobalWind = Vector3.new(4, 0, 2)
            assert(game.World.GlobalWind == Vector3.new(4, 0, 2))
        )lua", "environment.luau");
        check(result.empty(), "Luau: " + result);
    }

    // Regression: `game.World.X` chains must read live values, not a value
    // Luau resolved when the chunk loaded (import caching).
    void testLiveGameChains() {
        World world;
        LuauRuntime runtime{world, std::chrono::milliseconds{500}};
        const std::string result = runtime.execute(
            "game.World.GlobalWind = Vector3.new(4, 0, 2) "
            "assert(game.World.GlobalWind == Vector3.new(4, 0, 2), 'read a stale value: ' .. tostring(game.World.GlobalWind))",
            "live.luau");
        check(result.empty(), "Luau: " + result);
    }
}

int main() {
    try {
        testSunPath();
        testTransmittance();
        testEnvironment();
        testLiveGameChains();
        testReflectionAndLuau();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "environment ok\n";
    return 0;
}
