#pragma once
#include <cstdint>
#include <string>

// Draws the server's actor positions over the game world, to compare where the
// server thinks an actor is with where the client shows it.
namespace world_markers
{
// Call once per ImGui frame. Uses its own connection, so the inspector's
// subscription is left alone. Does nothing while disabled.
void Draw(bool enabled, const std::string &host, std::uint16_t port);
const char *Status();
} // namespace world_markers
