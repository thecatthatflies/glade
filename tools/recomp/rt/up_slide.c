// Where dyld put UnityPlayer.dylib relative to its own addresses. Lifted UnityPlayer code reads it
// for every absolute address, so it lives in the core library the lifted code links against (the
// mod loader opens mods privately, so a definition in the mod itself isn't visible to it).
#include <stdint.h>
uint64_t up_slide;
