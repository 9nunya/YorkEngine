#ifndef YORK_ENGINE_COOKED_ASSETS_HXX
#define YORK_ENGINE_COOKED_ASSETS_HXX

#include <functional>
#include <string>
#include <string_view>

#include "types/scene_data.hxx"

namespace york::engine::pack {
    // A model/texture asset cooked to the runtime's own binary form (F5): the
    // uploadable VisualAssetBundle with no importer, no glTF/OBJ source. The
    // build cooks each referenced asset once; the player reads it straight
    // back and uploads it, so no model source ships in the game. Images that
    // are still encoded stay so: their pixels take many times the room.
    [[nodiscard]] std::string cookBundle(const types::VisualAssetBundle &bundle);
    [[nodiscard]] types::VisualAssetBundle readBundle(std::string_view data,
                                                      const std::function<void(float)> &progress = {});
}

#endif // YORK_ENGINE_COOKED_ASSETS_HXX
