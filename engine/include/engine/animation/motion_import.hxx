#ifndef YORK_ENGINE_MOTION_IMPORT_HXX
#define YORK_ENGINE_MOTION_IMPORT_HXX

#include <string>

#include "engine/animation/motion_database.hxx"
#include "engine/animation/skeleton.hxx"
#include "types/animation_data.hxx"

namespace york::engine {
    // Appends `clip` to `database` as one new range. The clip must already be
    // authored against `skeleton` (the rig the database's joint names come
    // from); it is resampled to the database's frame time, and model-space
    // root motion, contacts and motion-matching features are recomputed for
    // the new frames. Existing ranges are left untouched.
    //
    // Throws std::runtime_error when the clip cannot be represented: missing
    // joints, a non-standard feature layout, a zero-length clip, or a joint
    // hierarchy the database does not store.
    [[nodiscard]] MotionDatabase::Data importAnimationIntoMotionDatabase(
        const MotionDatabase::Data &database, const types::AnimationClipData &clip,
        const Skeleton &skeleton, std::string rangeName);
}

#endif // YORK_ENGINE_MOTION_IMPORT_HXX
