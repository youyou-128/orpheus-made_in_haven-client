#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
namespace camera_capture
{
struct Candidate
{
  std::uintptr_t block = 0;
  std::uint32_t groupSize = 0;
  std::array<float, 16> projection = {};
  std::array<float, 16> view = {};
  std::array<float, 16> world = {};
};
void CaptureFirstPose();
void CaptureSecondPose();
// Automatic alternative to the two poses, used by world_markers:
//   1. ScanInBackground() collects every camera block in GPU-visible memory.
//   2. Follow() runs each frame and returns the live camera, or nothing if no block
//      sits within `radius` metres of one of `points` (the players' server positions).
void ScanInBackground();
std::optional<Candidate> Follow(const std::vector<std::array<float, 3>> &points, float radius);
void Clear();
bool Capturing();
std::string Status();
void Shutdown();
std::vector<Candidate> Snapshot();
} // namespace camera_capture
