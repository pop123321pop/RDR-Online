#pragma once
#include <cstdint>

struct X86Context;

namespace game {
// Draws a render bucket that holds more than the engine's 200 entries, in batches of 200 through the game's own
// bucket draw. False when the bucket has no overflow: the caller runs the game's draw as it is.
bool BucketDrawOverflow(X86Context& ctx, uint8_t* base);
}  // namespace game
