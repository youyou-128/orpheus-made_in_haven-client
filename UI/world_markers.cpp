#include "world_markers.hpp"
#include "camera_capture.hpp"
#include "debug_client.hpp"
#include "imgui.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <optional>
#include <vector>

namespace world_markers
{
namespace
{
constexpr float kCameraRadius = 4.0f; // metres between a player's feet and the camera
debug_client::Client g_Client;
bool g_Subscribed = false;
double g_NextTry = 0, g_NextScan = 0;
const char *g_Status = "Off";

struct Screen { float x, y, depth; }; // pixels, pixels, metres from the camera

// World position -> screen position. The game uses row vectors:
// clip = point * view * projection. Returns nothing for points behind the camera.
std::optional<Screen> Project(const camera_capture::Candidate &c, float x, float y, float z, ImVec2 size)
{
  const float in[4] = {x, y, z, 1.0f};
  float eye[4] = {}, clip[4] = {}; // eye = camera space
  for (int col = 0; col < 4; ++col)
    for (int row = 0; row < 4; ++row) eye[col] += in[row] * c.view[row * 4 + col];
  for (int col = 0; col < 4; ++col)
    for (int row = 0; row < 4; ++row) clip[col] += eye[row] * c.projection[row * 4 + col];
  clip[3] = eye[2]; // m[3] holds an unrelated 1.0; only m[11] feeds w
  if (!(clip[3] > 0.05f)) return std::nullopt;
  // The game letterboxes: use the centred area that has the camera's aspect.
  const float aspect = std::fabs(c.projection[5] / c.projection[0]);
  const float w = std::fmin(size.x, size.y * aspect), h = w / aspect;
  return Screen{(size.x - w) * 0.5f + (clip[0] / clip[3] * 0.5f + 0.5f) * w,
                (size.y - h) * 0.5f + (0.5f - clip[1] / clip[3] * 0.5f) * h, clip[3]};
}

// Connect -> list matches -> subscribe to the first one -> ask for fresh positions.
// Called every frame; retries at most every five seconds.
void UpdateConnection(const std::string &host, std::uint16_t port, double now)
{
  if (!g_Client.connected()) {
    g_Subscribed = false;
    if (now < g_NextTry) return;
    g_NextTry = now + 5.0;
    if (g_Client.Connect(host, port)) g_Client.SubscribeMatches();
    return;
  }
  g_Client.Pump();
  if (!g_Subscribed && !g_Client.matches().empty()) {
    const std::string id = g_Client.matches().front().id;
    g_Subscribed = g_Client.SubscribeMatch(id);
    g_NextTry = now + 5.0;
  } else if (g_Subscribed && !g_Client.detail() && now > g_NextTry) {
    g_Subscribed = false; // the match ended
    g_Client.SubscribeMatches();
  }
  if (g_Subscribed) g_Client.RequestMatchSample();
}
} // namespace

const char *Status() { return g_Status; }

void Draw(bool enabled, const std::string &host, std::uint16_t port)
{
  if (!enabled) {
    if (g_Client.connected()) g_Client.Disconnect();
    g_Subscribed = false;
    g_NextTry = 0;
    g_Status = "Off";
    return;
  }
  const double now = ImGui::GetTime();
  UpdateConnection(host, port, now);
  const auto &detail = g_Client.detail();
  if (!detail) {
    g_Status = "Waiting for a match";
    return;
  }

  // Step 1: find the camera. It is always close to a living player, so the server's
  // player positions tell the right camera from the shadow and menu ones.
  std::vector<std::array<float, 3>> players;
  for (const auto &actor : detail->actors)
    if (actor.isPlayer && actor.alive) players.push_back({actor.x, actor.y, actor.z});
  const auto camera = camera_capture::Follow(players, kCameraRadius);
  if (!camera) {
    g_Status = players.empty() ? "Waiting for a living player" : "Looking for the camera";
    if (!players.empty() && now > g_NextScan && !camera_capture::Capturing()) {
      g_NextScan = now + 2.0;
      camera_capture::ScanInBackground();
    }
    return;
  }
  g_Status = "Following the camera";

  // Step 2: find the local player, the one the camera sits on. Used for team colours
  // and to avoid drawing a marker under our own feet.
  const debug_client::Actor *self = nullptr;
  float nearest = kCameraRadius;
  for (const auto &actor : detail->actors) {
    if (!actor.isPlayer || !actor.alive) continue;
    const float distance = std::hypot(camera->world[12] - actor.x, camera->world[13] - actor.y,
                                      camera->world[14] - actor.z);
    if (distance <= nearest) { nearest = distance; self = &actor; }
  }

  // Step 3: draw a dot at each actor's feet and a line up to about head height.
  // Blue is our team, pink is the enemy.
  const ImVec2 size = ImGui::GetIO().DisplaySize;
  auto *list = ImGui::GetBackgroundDrawList();
  for (const auto &actor : detail->actors) {
    if (&actor == self || !actor.alive) continue;
    const auto feet = Project(*camera, actor.x, actor.y, actor.z, size);
    if (!feet) continue;
    const ImU32 color = self && actor.team == self->team ? IM_COL32(80, 200, 255, 255)
                                                         : IM_COL32(255, 70, 200, 255);
    if (const auto head = Project(*camera, actor.x, actor.y + 1.8f, actor.z, size))
      list->AddLine({feet->x, feet->y}, {head->x, head->y}, color, 2.0f);
    list->AddCircleFilled({feet->x, feet->y}, 5.0f, color);
    list->AddCircle({feet->x, feet->y}, 6.0f, IM_COL32_BLACK);
    char text[32];
    std::snprintf(text, sizeof(text), "%.0f m", feet->depth);
    list->AddText({feet->x + 9.0f, feet->y - 8.0f}, color, text);
  }
}
} // namespace world_markers
