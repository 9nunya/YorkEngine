#ifndef YORK_ENGINE_ANIMATION_DOCUMENT_HXX
#define YORK_ENGINE_ANIMATION_DOCUMENT_HXX

#include <string>
#include <string_view>

#include "types/animation_data.hxx"

namespace york::engine {
    // Project-authored animation clips. Unlike glTF, this format carries only
    // one clip and uses stable asset IDs, so the editor can save over it while
    // scripts keep loading the same ID.
    inline constexpr std::string_view kAnimationDocumentExtension{".yorkanim"};

    [[nodiscard]] bool isAnimationDocumentPath(std::string_view path);

    // Throws std::runtime_error for malformed or unsupported documents.
    [[nodiscard]] types::AnimationClipData parseAnimationDocument(std::string_view json);

    // The inverse of parseAnimationDocument. Throws std::runtime_error when the
    // clip cannot be represented (non-finite values, mismatched key counts).
    [[nodiscard]] std::string serializeAnimationDocument(const types::AnimationClipData &clip);
}

#endif // YORK_ENGINE_ANIMATION_DOCUMENT_HXX
