// The one translation unit that compiles miniaudio. Everything else includes
// the header only. Order as miniaudio documents it: the stb_vorbis header
// first so miniaudio can decode ogg vorbis, then miniaudio, then the
// stb_vorbis implementation. The implementation leaves one-letter macros
// (L, C, R) defined, which break the Windows headers miniaudio includes if
// it comes first.
#define STB_VORBIS_HEADER_ONLY
#include "extras/stb_vorbis.c"

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#undef STB_VORBIS_HEADER_ONLY
#include "extras/stb_vorbis.c"
