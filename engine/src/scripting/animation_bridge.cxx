#include "engine/scripting/detail/animation_bridge.hxx"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <new>
#include <stdexcept>
#include <utility>

#include "engine/animation/animator_instance.hxx"
#include "engine/animation/motion_matcher_instance.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/scripting/detail/constraint_bridge.hxx"
#include "engine/scripting/detail/enum_bridge.hxx"
#include "engine/scripting/detail/value_bridge.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine {
    namespace {
        using scripting::detail::checkInstance;
        using scripting::detail::dispatchSignal;
        using scripting::detail::invalidateSignal;
        using scripting::detail::pushSignal;
        using scripting::detail::Signal;

        constexpr const char *trackMeta = "York.AnimationTrack";

        struct TrackUserdata {
            std::shared_ptr<AnimationTrack> track;
        };

        float checkFloat(lua_State *state, const int index) {
            const double value = luaL_checknumber(state, index);
            if (!std::isfinite(value))
                luaL_error(state, "number must be finite");
            return static_cast<float>(value);
        }

        float optFloat(lua_State *state, const int index, const float fallback) {
            return lua_isnoneornil(state, index) ? fallback : checkFloat(state, index);
        }

        AnimationTrack &checkTrack(lua_State *state, const int index) {
            auto *data = static_cast<TrackUserdata *>(luaL_checkudata(state, index, trackMeta));
            return *data->track;
        }

        void pushTrack(lua_State *state, std::shared_ptr<AnimationTrack> track) {
            auto *storage = lua_newuserdatadtor(state, sizeof(TrackUserdata), [](lua_State *, void *value) {
                static_cast<TrackUserdata *>(value)->~TrackUserdata();
            });
            new (storage) TrackUserdata{std::move(track)};
            luaL_getmetatable(state, trackMeta);
            lua_setmetatable(state, -2);
        }

        // Native errors become Luau errors with the same message.
        template <typename Function>
        void guarded(lua_State *state, Function &&function) {
            try {
                function();
            } catch (const std::exception &error) {
                luaL_error(state, "%s", error.what());
            }
        }

        // ---- AnimationTrack methods --------------------------------------

        int trackPlay(lua_State *state) {
            AnimationTrack &track = checkTrack(state, 1);
            const float fade = optFloat(state, 2, AnimationTrack::kDefaultFadeTime);
            const float weight = optFloat(state, 3, 1.0f);
            const float speed = optFloat(state, 4, 1.0f);
            guarded(state, [&] { track.play(fade, weight, speed); });
            return 0;
        }

        int trackStop(lua_State *state) {
            AnimationTrack &track = checkTrack(state, 1);
            const float fade = optFloat(state, 2, AnimationTrack::kDefaultFadeTime);
            guarded(state, [&] { track.stop(fade); });
            return 0;
        }

        int trackAdjustWeight(lua_State *state) {
            AnimationTrack &track = checkTrack(state, 1);
            const float weight = checkFloat(state, 2);
            const float fade = optFloat(state, 3, AnimationTrack::kDefaultFadeTime);
            guarded(state, [&] { track.adjustWeight(weight, fade); });
            return 0;
        }

        int trackAdjustSpeed(lua_State *state) {
            AnimationTrack &track = checkTrack(state, 1);
            const float speed = checkFloat(state, 2);
            guarded(state, [&] { track.adjustSpeed(speed); });
            return 0;
        }

        int trackSetJointWeight(lua_State *state) {
            AnimationTrack &track = checkTrack(state, 1);
            const char *joint = luaL_checkstring(state, 2);
            const float weight = checkFloat(state, 3);
            guarded(state, [&] { track.setJointWeight(joint, weight); });
            return 0;
        }

        // SetJointWeights({ [joint] = weight }, default?) replaces the mask.
        int trackSetJointWeights(lua_State *state) {
            AnimationTrack &track = checkTrack(state, 1);
            luaL_checktype(state, 2, LUA_TTABLE);
            const float fallback = optFloat(state, 3, 1.0f);
            // Validate everything first: a rejected table leaves the mask as it was.
            std::vector<std::pair<std::string, float>> weights;
            lua_pushnil(state);
            while (lua_next(state, 2) != 0) {
                if (lua_type(state, -2) != LUA_TSTRING || lua_type(state, -1) != LUA_TNUMBER)
                    luaL_error(state, "joint weights map joint names to numbers");
                const double weight = lua_tonumber(state, -1);
                if (!std::isfinite(weight))
                    luaL_error(state, "joint weight must be finite");
                weights.emplace_back(lua_tostring(state, -2), static_cast<float>(weight));
                lua_pop(state, 1);
            }
            guarded(state, [&] {
                track.clearJointWeights();
                track.setDefaultJointWeight(fallback);
                for (const auto &[joint, weight] : weights)
                    track.setJointWeight(joint, weight);
            });
            return 0;
        }

        int trackGetJointWeight(lua_State *state) {
            const AnimationTrack &track = checkTrack(state, 1);
            lua_pushnumber(state, track.jointWeight(luaL_checkstring(state, 2)));
            return 1;
        }

        int trackEquals(lua_State *state) {
            const auto *a = static_cast<TrackUserdata *>(luaL_checkudata(state, 1, trackMeta));
            const auto *b = static_cast<TrackUserdata *>(luaL_checkudata(state, 2, trackMeta));
            lua_pushboolean(state, a->track == b->track ? 1 : 0);
            return 1;
        }

        int trackToString(lua_State *state) {
            const AnimationTrack &track = checkTrack(state, 1);
            lua_pushfstring(state, "AnimationTrack(%s)", track.name().c_str());
            return 1;
        }

        // ---- Animator methods ----------------------------------------------

        AnimatorInstance &requireAnimator(lua_State *state) {
            auto *animator = dynamic_cast<AnimatorInstance *>(&checkInstance(state, 1));
            if (animator == nullptr)
                luaL_error(state, "method does not apply to this Instance");
            return *animator;
        }

        int animatorPlayingTracks(lua_State *state) {
            const auto tracks = requireAnimator(state).playingTracks();
            lua_createtable(state, static_cast<int>(tracks.size()), 0);
            for (std::size_t index = 0; index < tracks.size(); ++index) {
                pushTrack(state, tracks[index]);
                lua_rawseti(state, -2, static_cast<int>(index + 1));
            }
            return 1;
        }

        int animatorStopAll(lua_State *state) {
            AnimatorInstance &animator = requireAnimator(state);
            const float fade = optFloat(state, 2, AnimationTrack::kDefaultFadeTime);
            guarded(state, [&] { animator.stopAll(fade); });
            return 0;
        }

        int animatorJointPFrame(lua_State *state) {
            AnimatorInstance &animator = requireAnimator(state);
            const auto frame = animator.evaluatedPFrame(luaL_checkstring(state, 2));
            if (frame) scripting::detail::pushPFrame(state, *frame);
            else lua_pushnil(state);
            return 1;
        }

        // ---- MotionMatcher methods -----------------------------------------

        MotionMatcherInstance &requireMatcher(lua_State *state) {
            auto *matcher = dynamic_cast<MotionMatcherInstance *>(&checkInstance(state, 1));
            if (matcher == nullptr)
                luaL_error(state, "method does not apply to this Instance");
            return *matcher;
        }

        void pushVector3(lua_State *state, const glm::vec3 &value) { lua_pushvector(state, value.x, value.y, value.z); }

        // A Luau array of Vector3s.
        std::vector<glm::vec3> checkVectorArray(lua_State *state, const int index) {
            luaL_checktype(state, index, LUA_TTABLE);
            std::vector<glm::vec3> values;
            const int count = lua_objlen(state, index);
            if (count > 64)
                luaL_error(state, "at most 64 trajectory points");
            values.reserve(static_cast<std::size_t>(count));
            for (int i = 1; i <= count; ++i) {
                lua_rawgeti(state, index, i);
                const float *v = lua_tovector(state, -1);
                if (v == nullptr)
                    luaL_error(state, "trajectory entry %d is not a Vector3", i);
                if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2]))
                    luaL_error(state, "trajectory entry %d is not finite", i);
                values.emplace_back(v[0], v[1], v[2]);
                lua_pop(state, 1);
            }
            return values;
        }

        int matcherSetTrajectory(lua_State *state) {
            MotionMatcherInstance &matcher = requireMatcher(state);
            const std::vector<glm::vec3> positions = checkVectorArray(state, 2);
            const std::vector<glm::vec3> directions = checkVectorArray(state, 3);
            guarded(state, [&] { matcher.setTrajectory(positions, directions); });
            return 0;
        }

        int matcherRequestSearch(lua_State *state) {
            MotionMatcherInstance &matcher = requireMatcher(state);
            if (matcher.matcher() != nullptr)
                matcher.matcher()->requestSearch();
            return 0;
        }

        int matcherReset(lua_State *state) {
            MotionMatcherInstance &matcher = requireMatcher(state);
            if (matcher.matcher() == nullptr)
                luaL_error(state, "MotionMatcher has no database; call LoadDatabase first");
            const auto frame = luaL_optinteger(state, 2, 0);
            if (frame < 0)
                luaL_error(state, "frame must not be negative");
            guarded(state, [&] { matcher.matcher()->reset(static_cast<uint32_t>(frame)); });
            return 0;
        }

        int matcherSetRangeTag(lua_State *state) {
            MotionMatcherInstance &matcher = requireMatcher(state);
            if (matcher.matcher() == nullptr)
                luaL_error(state, "MotionMatcher has no database; call LoadDatabase first");
            const std::string tag = luaL_checkstring(state, 2);
            guarded(state, [&] { matcher.matcher()->setRangeTag(tag); });
            return 0;
        }

        int matcherPlayRange(lua_State *state) {
            MotionMatcherInstance &matcher = requireMatcher(state);
            if (matcher.matcher() == nullptr)
                luaL_error(state, "MotionMatcher has no database; call LoadDatabase first");
            const std::string name = luaL_checkstring(state, 2);
            const double start = luaL_optnumber(state, 3, 0.0);
            if (!std::isfinite(start) || start < 0.0)
                luaL_error(state, "PlayRange start frame must be a non-negative number");
            const auto startFrame = static_cast<uint32_t>(std::min(start, 4294967295.0));
            // Optional 4th argument: blend (inertialize) from the current pose.
            const bool blend = lua_toboolean(state, 4) != 0;
            guarded(state, [&] { matcher.matcher()->playRange(name, startFrame, blend); });
            return 0;
        }

        int matcherClearRangeLock(lua_State *state) {
            MotionMatcherInstance &matcher = requireMatcher(state);
            if (matcher.matcher() != nullptr)
                matcher.matcher()->clearRangeLock();
            return 0;
        }

        // Read-only outputs; nil-ish defaults before a database is loaded.
        bool pushMatcherOutput(lua_State *state, const MotionMatcherInstance &instance, const std::string_view key) {
            const MotionMatcher *matcher = instance.matcher();
            if (key == "Database") {
                lua_pushlstring(state, instance.databaseAsset().data(), instance.databaseAsset().size());
            } else if (key == "RootVelocity") {
                pushVector3(state, matcher ? matcher->rootVelocity() : glm::vec3{0.0f});
            } else if (key == "RootYawRate") {
                lua_pushnumber(state, matcher ? matcher->rootYawRate() : 0.0);
            } else if (key == "CurrentRange") {
                if (matcher) lua_pushlstring(state, matcher->rangeName().data(), matcher->rangeName().size());
                else lua_pushstring(state, "");
            } else if (key == "RangeTag") {
                if (matcher) lua_pushlstring(state, matcher->rangeTag().data(), matcher->rangeTag().size());
                else lua_pushstring(state, "");
            } else if (key == "RangeFinished") {
                lua_pushboolean(state, matcher && matcher->rangeFinished() ? 1 : 0);
            } else if (key == "CurrentFrame") {
                lua_pushinteger(state, matcher ? static_cast<int>(matcher->frame()) : 0);
            } else if (key == "Contacts") {
                // Bit 1 = left foot planted, bit 2 = right foot planted.
                lua_pushinteger(state, matcher ? matcher->contacts() : 0);
            } else if (key == "LastCost") {
                lua_pushnumber(state, matcher ? matcher->lastCost() : 0.0);
            } else if (key == "Transitions") {
                lua_pushnumber(state, matcher ? static_cast<double>(matcher->transitions()) : 0.0);
            } else if (key == "BoundJointCount") {
                lua_pushinteger(state, static_cast<int>(instance.boundJointCount()));
            } else if (key == "TrajectoryTimes") {
                const auto *times = matcher ? &matcher->database().trajectoryTimes() : nullptr;
                lua_createtable(state, times ? static_cast<int>(times->size()) : 0, 0);
                if (times)
                    for (std::size_t i = 0; i < times->size(); ++i) {
                        lua_pushnumber(state, (*times)[i]);
                        lua_rawseti(state, -2, static_cast<int>(i + 1));
                    }
            } else {
                return false;
            }
            return true;
        }

        // ---- MeshPart joint methods ----------------------------------------

        MeshPartInstance &requireSkinned(lua_State *state) {
            Instance &instance = checkInstance(state, 1);
            auto *mesh = instance.instanceType() == InstanceType::MeshPart ? static_cast<MeshPartInstance *>(&instance)
                                                                           : dynamic_cast<MeshPartInstance *>(&instance);
            if (mesh == nullptr)
                luaL_error(state, "method does not apply to this Instance");
            return *mesh;
        }

        uint32_t checkJoint(lua_State *state, MeshPartInstance &mesh, const int index) {
            const char *name = luaL_checkstring(state, index);
            const auto joint = mesh.findJoint(name);
            if (!joint)
                luaL_error(state, "MeshPart has no joint named '%s'", name);
            return *joint;
        }

        int meshJointNames(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            if (!mesh.skinned()) {
                lua_createtable(state, 0, 0);
                return 1;
            }
            const Skeleton &skeleton = *mesh.skin()->skeleton;
            lua_createtable(state, static_cast<int>(skeleton.jointCount()), 0);
            for (uint32_t joint = 0; joint < skeleton.jointCount(); ++joint) {
                const std::string &name = skeleton.jointName(joint);
                lua_pushlstring(state, name.data(), name.size());
                lua_rawseti(state, -2, static_cast<int>(joint + 1));
            }
            return 1;
        }

        int meshJointWorldPFrame(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const uint32_t joint = checkJoint(state, mesh, 2);
            scripting::detail::pushPFrame(state, mesh.jointWorldPFrame(joint));
            return 1;
        }

        int meshJointPFrame(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const JointTransform &local = mesh.jointLocal(checkJoint(state, mesh, 2));
            scripting::detail::pushPFrame(state, PFrame{local.translation, local.rotation});
            return 1;
        }

        // Poses a joint directly (procedural aim, IK). An Animator driving
        // the same joint writes over it on its next update.
        int meshSetJointPFrame(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const uint32_t joint = checkJoint(state, mesh, 2);
            const PFrame frame = scripting::detail::checkPFrame(state, 3);
            JointTransform local = mesh.jointLocal(joint);
            local.translation = frame.position;
            local.rotation = glm::normalize(frame.rotation);
            guarded(state, [&] { mesh.setJointLocal(joint, local); });
            return 0;
        }

        // mesh:SetMorphs({ [name] = weight }?): this part's own shape.
        int meshSetMorphs(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            std::vector<std::pair<std::string, float>> weights;
            if (!lua_isnoneornil(state, 2)) {
                luaL_checktype(state, 2, LUA_TTABLE);
                lua_pushnil(state);
                while (lua_next(state, 2) != 0) {
                    if (lua_type(state, -2) != LUA_TSTRING || lua_type(state, -1) != LUA_TNUMBER)
                        luaL_error(state, "SetMorphs takes a table of morph names to numbers");
                    weights.emplace_back(lua_tostring(state, -2), static_cast<float>(lua_tonumber(state, -1)));
                    lua_pop(state, 1);
                }
            }
            // A table has no order of its own; float sums must not depend on it.
            std::sort(weights.begin(), weights.end());
            guarded(state, [&] { mesh.setMorphs(weights); });
            return 0;
        }

        // garment:WearOn(body?): takes the body's pose from now on.
        int meshWearOn(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            MeshPartInstance *body = nullptr;
            if (!lua_isnoneornil(state, 2)) {
                body = dynamic_cast<MeshPartInstance *>(&checkInstance(state, 2));
                if (body == nullptr || !body->skinned())
                    luaL_error(state, "WearOn takes a skinned MeshPart or nil");
            }
            guarded(state, [&] { mesh.wearOn(body); });
            return 0;
        }

        int meshMorphNames(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const auto &morphs = mesh.skin()->morphs;
            lua_createtable(state, morphs ? static_cast<int>(morphs->size()) : 0, 0);
            if (morphs)
                for (std::size_t index = 0; index < morphs->size(); ++index) {
                    lua_pushlstring(state, (*morphs)[index].name.data(), (*morphs)[index].name.size());
                    lua_rawseti(state, -2, static_cast<int>(index) + 1);
                }
            return 1;
        }

        int meshClosestSkinVertex(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const float *v = luaL_checkvector(state, 2);
            const auto vertex = mesh.closestSkinVertex({v[0], v[1], v[2]});
            if (vertex) lua_pushinteger(state, static_cast<lua_Integer>(*vertex) + 1);
            else lua_pushnil(state);
            return 1;
        }

        // mesh:GetBoneHull(joint, minWeight?): the points of the convex hull of the skin that joint
        // carries, in the joint's own frame (a collider in the shape of the visible mesh).
        int meshBoneHull(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const uint32_t joint = checkJoint(state, mesh, 2);
            const float minWeight = optFloat(state, 3, 0.5f);
            std::vector<glm::vec3> points;
            guarded(state, [&] { points = mesh.boneHullPoints(joint, minWeight); });
            lua_createtable(state, static_cast<int>(points.size()), 0);
            for (std::size_t index = 0; index < points.size(); ++index) {
                lua_pushvector(state, points[index].x, points[index].y, points[index].z);
                lua_rawseti(state, -2, static_cast<int>(index) + 1);
            }
            return 1;
        }

        int meshSkinVertexWorldPFrame(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const auto index = luaL_checkinteger(state, 2);
            if (index < 1) luaL_error(state, "skin vertex index must be positive");
            guarded(state, [&] { scripting::detail::pushPFrame(state, mesh.skinVertexWorldPFrame(static_cast<uint32_t>(index - 1))); });
            return 1;
        }

        // mesh:Stain(point, radius, color, amount?, wetness?, residue?, clot?, dryRate?):
        // `color` is a Color3 (sRGB, as every Color3 is), laid down as linear
        // albedo. residue (0..1, default 1) is how much of the stain's coverage
        // is left once dry (water 0), clot (0..1, default 0) how much it darkens
        // and browns as it dries (blood), dryRate (1/s, default 0.09) how fast.
        int meshStain(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const float *v = luaL_checkvector(state, 2);
            const glm::vec3 point{v[0], v[1], v[2]};
            const float radius = checkFloat(state, 3);
            const glm::vec3 srgb = scripting::detail::checkColor(state, 4);
            const glm::vec3 linear = glm::pow(glm::clamp(srgb, 0.0f, 1.0f), glm::vec3{2.2f});
            const float amount = optFloat(state, 5, 1.0f);
            const float wetness = optFloat(state, 6, 1.0f);
            const float residue = optFloat(state, 7, 1.0f);
            const float clot = optFloat(state, 8, 0.0f);
            const float dryRate = optFloat(state, 9, 0.09f);
            guarded(state, [&] { mesh.stain(point, radius, linear, amount, wetness, residue, clot, dryRate); });
            return 0;
        }

        int meshSetHandCurl(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const char *joint = luaL_checkstring(state, 2);
            const float amount = checkFloat(state, 3);
            const float direction = optFloat(state, 4, 1.0f);
            guarded(state, [&] { mesh.setHandCurl(joint, amount, direction); });
            return 0;
        }

        int meshHideUnder(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            auto *garment = dynamic_cast<MeshPartInstance *>(&checkInstance(state, 2));
            if (garment == nullptr)
                luaL_error(state, "HideUnder needs a MeshPart garment");
            const float reach = optFloat(state, 3, 0.05f);
            std::size_t count = 0;
            guarded(state, [&] { count = mesh.hideUnder(*garment, reach); });
            lua_pushnumber(state, static_cast<double>(count));
            return 1;
        }

        int meshShowHidden(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const MeshPartInstance *garment = nullptr;
            if (!lua_isnoneornil(state, 2)) {
                garment = dynamic_cast<MeshPartInstance *>(&checkInstance(state, 2));
                if (garment == nullptr)
                    luaL_error(state, "ShowHidden takes a MeshPart garment or nil");
            }
            mesh.showHidden(garment);
            return 0;
        }

        // Reads a cloth settings table ({ Gravity = 9.81, ... }) over `base`.
        MeshPartInstance::ClothSettings checkClothSettings(lua_State *state, const int index,
                                                          MeshPartInstance::ClothSettings base) {
            if (lua_isnoneornil(state, index)) return base;
            luaL_checktype(state, index, LUA_TTABLE);
            const auto field = [&](const char *name, float &out) {
                lua_getfield(state, index, name);
                if (!lua_isnil(state, -1)) out = checkFloat(state, -1);
                lua_pop(state, 1);
            };
            field("MaxDistanceScale", base.maxDistanceScale);
            field("Gravity", base.gravity);
            field("Damping", base.damping);
            field("Inertia", base.inertia);
            field("Shape", base.shape);
            field("Stretch", base.stretch);
            field("Compression", base.compression);
            field("Backstop", base.backstop);
            float iterations = static_cast<float>(base.iterations);
            field("Iterations", iterations);
            base.iterations = static_cast<int>(iterations);
            return base;
        }

        int meshEnableCloth(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const auto settings = checkClothSettings(state, 2, mesh.clothSettings());
            bool enabled = false;
            guarded(state, [&] { enabled = mesh.enableCloth(settings); });
            lua_pushboolean(state, enabled ? 1 : 0);
            return 1;
        }

        int meshSetClothSettings(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const auto settings = checkClothSettings(state, 2, mesh.clothSettings());
            guarded(state, [&] { mesh.setClothSettings(settings); });
            return 0;
        }

        // { { Joint = "chest", From = Vector3, To = Vector3, Radius = 0.12 }, ... }
        int meshSetClothColliders(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            luaL_checktype(state, 2, LUA_TTABLE);
            const int count = lua_objlen(state, 2);
            for (int i = 1; i <= count; ++i) {
                lua_rawgeti(state, 2, i);
                luaL_checktype(state, -1, LUA_TTABLE);
                lua_pop(state, 1);
            }
            std::vector<MeshPartInstance::ClothCollider> colliders;
            guarded(state, [&] {
                for (int i = 1; i <= count; ++i) {
                    lua_rawgeti(state, 2, i);
                    MeshPartInstance::ClothCollider collider;
                    lua_getfield(state, -1, "Joint");
                    const char *name = lua_tostring(state, -1);
                    const auto joint = name ? mesh.skin()->skeleton->findJoint(name) : std::nullopt;
                    if (!joint) throw std::invalid_argument("SetClothColliders: no such Joint");
                    collider.joint = *joint;
                    lua_pop(state, 1);
                    const auto point = [&](const char *key) {
                        lua_getfield(state, -1, key);
                        const float *v = lua_tovector(state, -1);
                        if (!v) throw std::invalid_argument("SetClothColliders: From and To are Vector3s");
                        const glm::vec3 at{v[0], v[1], v[2]};
                        lua_pop(state, 1);
                        return at;
                    };
                    collider.from = point("From");
                    collider.to = point("To");
                    lua_getfield(state, -1, "Radius");
                    collider.radius = static_cast<float>(lua_tonumber(state, -1));
                    lua_pop(state, 2);
                    colliders.push_back(collider);
                }
                mesh.setClothColliders(std::move(colliders));
            });
            return 0;
        }

        int meshDisableCloth(lua_State *state) {
            requireSkinned(state).disableCloth();
            return 0;
        }

        int meshResetCloth(lua_State *state) {
            requireSkinned(state).resetCloth();
            return 0;
        }

        int meshSkinVertexPrimitive(lua_State *state) {
            const MeshPartInstance &mesh = requireSkinned(state);
            const auto index = luaL_checkinteger(state, 2);
            if (index < 1) luaL_error(state, "skin vertex index must be positive");
            lua_pushinteger(state, static_cast<lua_Integer>(mesh.skinVertexPrimitive(static_cast<uint32_t>(index - 1))) + 1);
            return 1;
        }

        int meshSkinVertexHidden(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const auto index = luaL_checkinteger(state, 2);
            if (index < 1) luaL_error(state, "skin vertex index must be positive");
            lua_pushboolean(state, mesh.skinVertexHidden(static_cast<uint32_t>(index - 1)));
            return 1;
        }

        int meshRestDirection(lua_State *state) {
            MeshPartInstance &mesh = requireSkinned(state);
            const auto index = luaL_checkinteger(state, 2);
            if (index < 1) luaL_error(state, "skin vertex index must be positive");
            const float *v = luaL_checkvector(state, 3);
            glm::vec3 rest{0.0f};
            guarded(state, [&] { rest = mesh.restDirection(static_cast<uint32_t>(index - 1), {v[0], v[1], v[2]}); });
            lua_pushvector(state, rest.x, rest.y, rest.z);
            return 1;
        }

        int meshClearStains(lua_State *state) {
            requireSkinned(state).clearStains();
            return 0;
        }

        int meshResetPose(lua_State *state) {
            requireSkinned(state).resetPose();
            return 0;
        }
    }

    class AnimationBridge::Impl {
    public:
        Impl(lua_State *state, Invoke invoke) : state{state}, invoke{std::move(invoke)} {}

        struct TrackSignals {
            std::weak_ptr<AnimationTrack> track;
            std::shared_ptr<Signal> stopped, didLoop, ended;
            Event<>::Connection stoppedConnection, didLoopConnection, endedConnection;
        };

        ~Impl() {
            for (auto &entry : signals)
                retire(entry);
        }

        void retire(TrackSignals &entry) {
            entry.stoppedConnection.disconnect();
            entry.didLoopConnection.disconnect();
            entry.endedConnection.disconnect();
            invalidateSignal(*entry.stopped);
            invalidateSignal(*entry.didLoop);
            invalidateSignal(*entry.ended);
        }

        TrackSignals &signalsFor(const std::shared_ptr<AnimationTrack> &track) {
            // Forget tracks that are gone; their signals can never fire.
            std::erase_if(signals, [this](TrackSignals &entry) {
                if (!entry.track.expired())
                    return false;
                retire(entry);
                return true;
            });
            for (TrackSignals &entry : signals)
                if (entry.track.lock() == track)
                    return entry;
            TrackSignals entry{
                .track = track,
                .stopped = std::make_shared<Signal>(state),
                .didLoop = std::make_shared<Signal>(state),
                .ended = std::make_shared<Signal>(state),
            };
            const auto relay = [this](const std::shared_ptr<Signal> &signal) {
                return [this, signal] { dispatchSignal(*signal, invoke, {}, diagnostics); };
            };
            entry.stoppedConnection = track->Stopped.connect(relay(entry.stopped));
            entry.didLoopConnection = track->DidLoop.connect(relay(entry.didLoop));
            entry.endedConnection = track->Ended.connect(relay(entry.ended));
            signals.push_back(std::move(entry));
            return signals.back();
        }

        static Impl &from(lua_State *state) {
            return *static_cast<Impl *>(lua_touserdata(state, lua_upvalueindex(1)));
        }

        static int trackIndex(lua_State *state) {
            Impl &bridge = from(state);
            auto *data = static_cast<TrackUserdata *>(luaL_checkudata(state, 1, trackMeta));
            AnimationTrack &track = *data->track;
            const std::string_view key{luaL_checkstring(state, 2)};
            if (key == "Name") lua_pushlstring(state, track.name().data(), track.name().size());
            else if (key == "Length") lua_pushnumber(state, track.length());
            else if (key == "IsPlaying") lua_pushboolean(state, track.isPlaying() ? 1 : 0);
            else if (key == "TimePosition") lua_pushnumber(state, track.timePosition());
            else if (key == "Speed") lua_pushnumber(state, track.speed());
            else if (key == "WeightCurrent") lua_pushnumber(state, track.weightCurrent());
            else if (key == "WeightTarget") lua_pushnumber(state, track.weightTarget());
            else if (key == "Looped") lua_pushboolean(state, track.looped() ? 1 : 0);
            else if (key == "Priority") scripting::detail::pushAnimationPriority(state, track.priority());
            else if (key == "Play") lua_pushcfunction(state, trackPlay, "Play");
            else if (key == "Stop") lua_pushcfunction(state, trackStop, "Stop");
            else if (key == "AdjustWeight") lua_pushcfunction(state, trackAdjustWeight, "AdjustWeight");
            else if (key == "AdjustSpeed") lua_pushcfunction(state, trackAdjustSpeed, "AdjustSpeed");
            else if (key == "SetJointWeight") lua_pushcfunction(state, trackSetJointWeight, "SetJointWeight");
            else if (key == "SetJointWeights") lua_pushcfunction(state, trackSetJointWeights, "SetJointWeights");
            else if (key == "GetJointWeight") lua_pushcfunction(state, trackGetJointWeight, "GetJointWeight");
            else if (key == "Stopped") pushSignal(state, bridge.signalsFor(data->track).stopped);
            else if (key == "DidLoop") pushSignal(state, bridge.signalsFor(data->track).didLoop);
            else if (key == "Ended") pushSignal(state, bridge.signalsFor(data->track).ended);
            else luaL_error(state, "unknown AnimationTrack member '%s'", std::string{key}.c_str());
            return 1;
        }

        static int trackNewIndex(lua_State *state) {
            AnimationTrack &track = checkTrack(state, 1);
            const std::string_view key{luaL_checkstring(state, 2)};
            if (key == "TimePosition") {
                const float time = checkFloat(state, 3);
                guarded(state, [&] { track.setTimePosition(time); });
            } else if (key == "Looped") {
                track.setLooped(luaL_checkboolean(state, 3) != 0);
            } else if (key == "Priority") {
                track.setPriority(scripting::detail::checkAnimationPriority(state, 3));
            } else {
                luaL_error(state, "AnimationTrack member '%s' cannot be assigned", std::string{key}.c_str());
            }
            return 0;
        }

        static int loadAnimation(lua_State *state) {
            Impl &bridge = from(state);
            AnimatorInstance &animator = requireAnimator(state);
            const std::string key{luaL_checkstring(state, 2)};
            std::string name = lua_isnoneornil(state, 3) ? std::string{} : std::string{luaL_checkstring(state, 3)};
            if (!bridge.resolver)
                luaL_error(state, "animation assets are unavailable in this runtime");
            std::shared_ptr<const AnimationClip> clip;
            if (const auto found = bridge.clipCache.find(key); found != bridge.clipCache.end()) {
                clip = found->second;
            } else {
                guarded(state, [&] { clip = bridge.resolver(key); });
                if (clip)
                    bridge.clipCache.emplace(key, clip);
            }
            if (!clip)
                luaL_error(state, "no animation clip '%s'", key.c_str());
            std::shared_ptr<AnimationTrack> track;
            guarded(state, [&] { track = animator.loadAnimation(std::move(clip), std::move(name)); });
            pushTrack(state, std::move(track));
            return 1;
        }

        static int loadMotionDatabase(lua_State *state) {
            Impl &bridge = from(state);
            MotionMatcherInstance &matcher = requireMatcher(state);
            const std::string assetId{luaL_checkstring(state, 2)};
            if (!bridge.motionResolver)
                luaL_error(state, "motion databases are unavailable in this runtime");
            std::shared_ptr<const MotionDatabase> database;
            if (const auto found = bridge.motionCache.find(assetId); found != bridge.motionCache.end()) {
                database = found->second;
            } else {
                guarded(state, [&] { database = bridge.motionResolver(assetId); });
                if (database)
                    bridge.motionCache.emplace(assetId, database);
            }
            if (!database)
                luaL_error(state, "no motion database '%s'", assetId.c_str());
            guarded(state, [&] { matcher.setDatabase(std::move(database), assetId); });
            return 0;
        }

        // mesh:SetWounds(sheet?): see YorkEngine.d.luau.
        static int meshSetWounds(lua_State *state) {
            auto &bridge = *static_cast<Impl *>(lua_tolightuserdata(state, lua_upvalueindex(1)));
            MeshPartInstance &mesh = requireSkinned(state);
            constexpr std::uint32_t kFull = 2048;
            if (lua_isnoneornil(state, 2)) {
                guarded(state, [&] { mesh.setWounds(nullptr, {}, std::array{kFull}); });
                return 0;
            }
            luaL_checktype(state, 2, LUA_TTABLE);
            const auto text = [&](const char *name) {
                lua_getfield(state, 2, name);
                if (!lua_isstring(state, -1)) luaL_error(state, "SetWounds needs %s, an image asset id", name);
                std::string value = lua_tostring(state, -1);
                lua_pop(state, 1);
                return value;
            };
            const std::string filter = text("Filter"), flesh = text("Flesh");
            std::vector<std::uint32_t> resolutions;
            const auto resolution = [&] {
                const double value = luaL_checknumber(state, -1);
                resolutions.push_back(value >= 0.0 && value <= 65536.0 ? static_cast<std::uint32_t>(value) : 0u);
            };
            lua_getfield(state, 2, "Resolution");
            if (lua_istable(state, -1))
                for (int i = 1; i <= lua_objlen(state, -1); ++i) {
                    lua_rawgeti(state, -1, i);
                    resolution();
                    lua_pop(state, 1);
                }
            else if (!lua_isnil(state, -1)) resolution();
            if (resolutions.empty()) resolutions.push_back(kFull);
            lua_pop(state, 1);

            std::vector<MeshPartInstance::Wound> wounds;
            lua_getfield(state, 2, "Wounds");
            if (!lua_isnil(state, -1)) {
                luaL_checktype(state, -1, LUA_TTABLE);
                const int list = lua_gettop(state), count = lua_objlen(state, list);
                wounds.reserve(static_cast<std::size_t>(count));
                for (int i = 1; i <= count; ++i) {
                    lua_rawgeti(state, list, i);
                    luaL_checktype(state, -1, LUA_TTABLE);
                    const int entry = lua_gettop(state);
                    const auto number = [&](const char *name, const float fallback) {
                        lua_getfield(state, entry, name);
                        const float value = optFloat(state, -1, fallback);
                        lua_pop(state, 1);
                        return value;
                    };
                    MeshPartInstance::Wound wound;
                    const float vertex = number("Vertex", 0.0f);
                    if (vertex < 1.0f) luaL_error(state, "a wound needs its skin Vertex");
                    wound.vertex = static_cast<std::uint32_t>(vertex) - 1;
                    wound.size.x = number("Width", 0.0f);
                    wound.size.y = number("Height", wound.size.x);
                    wound.angle = number("Angle", 0.0f);
                    wound.shift = number("Shift", 0.0f);
                    wound.amount = number("Amount", 1.0f);
                    wound.wetness = number("Wetness", 1.0f);
                    wound.relief = number("Relief", 0.0f);
                    if (const float only = number("Primitive", 0.0f); only >= 1.0f)
                        wound.primitive = static_cast<std::uint32_t>(only) - 1;
                    lua_getfield(state, entry, "Down");
                    if (!lua_isnil(state, -1)) {
                        const float *v = luaL_checkvector(state, -1);
                        wound.down = {v[0], v[1], v[2]};
                    }
                    lua_pop(state, 1);
                    lua_getfield(state, entry, "Cell");
                    if (!lua_isnil(state, -1)) {
                        luaL_checktype(state, -1, LUA_TTABLE);
                        for (int k = 0; k < 4; ++k) {
                            lua_rawgeti(state, -1, k + 1);
                            wound.cell[k] = checkFloat(state, -1);
                            lua_pop(state, 1);
                        }
                    }
                    lua_pop(state, 2);
                    wounds.push_back(wound);
                }
            }
            lua_pop(state, 1);
            if (!bridge.woundResolver) luaL_error(state, "SetWounds: assets are unavailable");
            guarded(state, [&] { mesh.setWounds(bridge.woundResolver(filter, flesh), wounds, resolutions); });
            return 0;
        }

        void install() {
            scripting::detail::installSignalMetatables(state);
            if (luaL_newmetatable(state, trackMeta)) {
                lua_pushlightuserdata(state, this);
                lua_pushcclosure(state, trackIndex, "AnimationTrack.__index", 1);
                lua_setfield(state, -2, "__index");
                lua_pushcfunction(state, trackNewIndex, "AnimationTrack.__newindex");
                lua_setfield(state, -2, "__newindex");
                lua_pushcfunction(state, trackEquals, "AnimationTrack.__eq");
                lua_setfield(state, -2, "__eq");
                lua_pushcfunction(state, trackToString, "AnimationTrack.__tostring");
                lua_setfield(state, -2, "__tostring");
                lua_pushstring(state, "AnimationTrack");
                lua_setfield(state, -2, "__type");
                lua_setreadonly(state, -1, true);
            }
            lua_pop(state, 1);
        }

        lua_State *state;
        Invoke invoke;
        ClipResolver resolver;
        MotionResolver motionResolver;
        WoundResolver woundResolver;
        // A sandbox can have many actors on the same database. Keep one
        // parsed copy per asset in this runtime; MotionMatcher still owns its
        // own cursor and pose, which is what differs between characters.
        std::map<std::string, std::shared_ptr<const AnimationClip>> clipCache;
        std::map<std::string, std::shared_ptr<const MotionDatabase>> motionCache;
        std::vector<TrackSignals> signals;
        std::vector<std::string> diagnostics;
    };

    AnimationBridge::AnimationBridge(lua_State *state, Invoke invoke)
        : impl_{std::make_unique<Impl>(state, std::move(invoke))} {}
    AnimationBridge::~AnimationBridge() = default;
    void AnimationBridge::install() { impl_->install(); }
    void AnimationBridge::setClipResolver(ClipResolver resolver) { impl_->resolver = std::move(resolver); }
    void AnimationBridge::setMotionResolver(MotionResolver resolver) { impl_->motionResolver = std::move(resolver); }
    void AnimationBridge::setWoundResolver(WoundResolver resolver) { impl_->woundResolver = std::move(resolver); }
    std::vector<std::string> AnimationBridge::takeDiagnostics() { return std::exchange(impl_->diagnostics, {}); }

    bool AnimationBridge::pushMember(lua_State *state, Instance &instance, const std::string_view key) {
        if (auto *matcher = dynamic_cast<MotionMatcherInstance *>(&instance)) {
            if (key == "LoadDatabase") {
                lua_pushlightuserdata(state, impl_.get());
                lua_pushcclosure(state, Impl::loadMotionDatabase, "LoadDatabase", 1);
            } else if (key == "SetTrajectory") {
                lua_pushcfunction(state, matcherSetTrajectory, "SetTrajectory");
            } else if (key == "RequestSearch") {
                lua_pushcfunction(state, matcherRequestSearch, "RequestSearch");
            } else if (key == "Reset") {
                lua_pushcfunction(state, matcherReset, "Reset");
            } else if (key == "SetRangeTag") {
                lua_pushcfunction(state, matcherSetRangeTag, "SetRangeTag");
            } else if (key == "PlayRange") {
                lua_pushcfunction(state, matcherPlayRange, "PlayRange");
            } else if (key == "ClearRangeLock") {
                lua_pushcfunction(state, matcherClearRangeLock, "ClearRangeLock");
            } else {
                return pushMatcherOutput(state, *matcher, key);
            }
            return true;
        }
        if (auto *animator = dynamic_cast<AnimatorInstance *>(&instance)) {
            if (key == "LoadAnimation") {
                lua_pushlightuserdata(state, impl_.get());
                lua_pushcclosure(state, Impl::loadAnimation, "LoadAnimation", 1);
            } else if (key == "GetPlayingAnimationTracks") {
                lua_pushcfunction(state, animatorPlayingTracks, "GetPlayingAnimationTracks");
            } else if (key == "StopAll") {
                lua_pushcfunction(state, animatorStopAll, "StopAll");
            } else if (key == "GetJointPFrame") {
                lua_pushcfunction(state, animatorJointPFrame, "GetJointPFrame");
            } else if (key == "ClipRotation") {
                scripting::detail::pushRotation(state, animator->clipRotation());
            } else {
                return false;
            }
            return true;
        }
        if (auto *mesh = dynamic_cast<MeshPartInstance *>(&instance)) {
            if (key == "IsSkinned") lua_pushboolean(state, mesh->skinned() ? 1 : 0);
            else if (key == "MeshAsset") lua_pushlstring(state, mesh->meshAsset().data(), mesh->meshAsset().size());
            else if (key == "GetJointNames") lua_pushcfunction(state, meshJointNames, "GetJointNames");
            else if (key == "GetJointWorldPFrame") lua_pushcfunction(state, meshJointWorldPFrame, "GetJointWorldPFrame");
            else if (key == "GetJointPFrame") lua_pushcfunction(state, meshJointPFrame, "GetJointPFrame");
            else if (key == "SetJointPFrame") lua_pushcfunction(state, meshSetJointPFrame, "SetJointPFrame");
            else if (key == "SetMorphs") lua_pushcfunction(state, meshSetMorphs, "SetMorphs");
            else if (key == "WearOn") lua_pushcfunction(state, meshWearOn, "WearOn");
            else if (key == "GetMorphNames") lua_pushcfunction(state, meshMorphNames, "GetMorphNames");
            else if (key == "ResetPose") lua_pushcfunction(state, meshResetPose, "ResetPose");
            else if (key == "GetClosestSkinVertex") lua_pushcfunction(state, meshClosestSkinVertex, "GetClosestSkinVertex");
            else if (key == "GetBoneHull") lua_pushcfunction(state, meshBoneHull, "GetBoneHull");
            else if (key == "GetSkinVertexWorldPFrame") lua_pushcfunction(state, meshSkinVertexWorldPFrame, "GetSkinVertexWorldPFrame");
            else if (key == "Stain") lua_pushcfunction(state, meshStain, "Stain");
            else if (key == "ClearStains") lua_pushcfunction(state, meshClearStains, "ClearStains");
            else if (key == "SetWounds") {
                lua_pushlightuserdata(state, impl_.get());
                lua_pushcclosure(state, Impl::meshSetWounds, "SetWounds", 1);
            }
            else if (key == "GetSkinVertexPrimitive") lua_pushcfunction(state, meshSkinVertexPrimitive, "GetSkinVertexPrimitive");
            else if (key == "GetRestDirection") lua_pushcfunction(state, meshRestDirection, "GetRestDirection");
            else if (key == "IsSkinVertexHidden") lua_pushcfunction(state, meshSkinVertexHidden, "IsSkinVertexHidden");
            else if (key == "HideUnder") lua_pushcfunction(state, meshHideUnder, "HideUnder");
            else if (key == "ShowHidden") lua_pushcfunction(state, meshShowHidden, "ShowHidden");
            else if (key == "SetHandCurl") lua_pushcfunction(state, meshSetHandCurl, "SetHandCurl");
            else if (key == "EnableCloth") lua_pushcfunction(state, meshEnableCloth, "EnableCloth");
            else if (key == "SetClothSettings") lua_pushcfunction(state, meshSetClothSettings, "SetClothSettings");
            else if (key == "SetClothColliders") lua_pushcfunction(state, meshSetClothColliders, "SetClothColliders");
            else if (key == "DisableCloth") lua_pushcfunction(state, meshDisableCloth, "DisableCloth");
            else if (key == "ResetCloth") lua_pushcfunction(state, meshResetCloth, "ResetCloth");
            else if (key == "ClothParticles") lua_pushnumber(state, static_cast<double>(mesh->clothParticleCount()));
            else if (key == "ClothMotion") {
                const glm::vec2 motion = mesh->clothMotion();
                lua_pushvector(state, motion.x, motion.y, 0.0f);
            }
            else return false;
            return true;
        }
        return false;
    }

    bool AnimationBridge::setMember(lua_State *state, Instance &instance, const std::string_view key,
                                    const int valueIndex) {
        auto *animator = dynamic_cast<AnimatorInstance *>(&instance);
        if (animator == nullptr || key != "ClipRotation")
            return false;
        const glm::quat rotation = scripting::detail::checkQuaternion(state, valueIndex);
        guarded(state, [&] { animator->setClipRotation(rotation); });
        return true;
    }
}
