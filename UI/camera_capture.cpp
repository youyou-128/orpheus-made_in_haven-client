#include "camera_capture.hpp"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <smmintrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace camera_capture
{
namespace
{
constexpr std::size_t kBlockBytes = 0xC0;
constexpr std::size_t kProjectionBytes = 0x40;
constexpr std::size_t kReadChunkBytes = 1u << 20;
constexpr std::size_t kMaxCandidates = 32768;
constexpr float kMinRotationDelta = 0.06f;
constexpr float kMaxEyeDelta = 0.50f;
constexpr std::uint8_t kWildcard = 0xFF;
constexpr std::array<std::uint8_t, kProjectionBytes> kProjectionSignature = {
    0xFF,0xFF,0xFF,0xFF, 0,0,0,0, 0,0,0,0, 0,0,0x80,0x3F,
    0,0,0,0, 0xFF,0xFF,0xFF,0xFF, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0xFF,0xFF,0xFF,0xFF, 0,0,0x80,0x3F,
    0,0,0,0, 0,0,0,0, 0xFF,0xFF,0xFF,0xFF, 0,0,0,0};
using GroupKey = std::tuple<std::int64_t, std::int64_t, std::int64_t,
                            std::int64_t, std::int64_t, std::int64_t>;
struct Group { std::size_t count = 0; Candidate lowest; };
enum class ScanPurpose { ReferencePose, ConfirmPose };
std::mutex g_Mutex;
std::vector<Candidate> g_Candidates;
std::vector<Candidate> g_ReferenceCandidates;
std::vector<Candidate> g_TrackingCandidates;
auto g_LastGroupCheck = std::chrono::steady_clock::time_point{};
std::thread g_Worker;
std::atomic<bool> g_Scanning{false};
std::string g_Status = "Idle";

bool Finite(float value) { return std::isfinite(value) && std::fabs(value) < 1.0e7f; }

bool HasProjectionSignature(const std::uint8_t *bytes)
{
  for(std::size_t i = 0; i < kProjectionSignature.size(); ++i)
    if(kProjectionSignature[i] != kWildcard && bytes[i] != kProjectionSignature[i])
      return false;
  return true;
}

bool CandidateFromBytes(std::uintptr_t block, const std::uint8_t *bytes, Candidate &candidate)
{
  if(!HasProjectionSignature(bytes))
    return false;
  std::array<float, 48> values{};
  std::memcpy(values.data(), bytes, kBlockBytes);
  // The first-person weapon has its own camera: same eye, narrower FOV, 0.01 near plane.
  if(std::fabs(values[14]) < 0.05f)
    return false;
  std::copy_n(values.begin(), 16, candidate.projection.begin());
  std::copy_n(values.begin() + 16, 16, candidate.view.begin());
  std::copy_n(values.begin() + 32, 16, candidate.world.begin());
  for(const int index : {0,1,2,4,5,6,8,9,10})
    if(!Finite(candidate.view[static_cast<std::size_t>(index)]))
      return false;
  for(const int index : {12,13,14})
    if(!Finite(candidate.world[static_cast<std::size_t>(index)]))
      return false;
  if(std::fabs(candidate.world[12]) + std::fabs(candidate.world[13]) +
         std::fabs(candidate.world[14]) <= 0.001f)
    return false;
  candidate.block = block;
  return true;
}

std::int64_t Quantize(float value, double scale)
{
  return static_cast<std::int64_t>(std::llround(static_cast<double>(value) * scale));
}

GroupKey MakeGroupKey(const Candidate &c)
{
  return {Quantize(c.view[0],1000.0), Quantize(c.view[1],1000.0),
          Quantize(c.view[2],1000.0), Quantize(c.world[12],100.0),
          Quantize(c.world[13],100.0), Quantize(c.world[14],100.0)};
}

bool IsReadable(const MEMORY_BASIC_INFORMATION &info)
{
  const DWORD p = info.Protect & 0xFF;
  return info.State == MEM_COMMIT && info.Type == MEM_PRIVATE &&
         (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0 &&
         (p == PAGE_READWRITE || p == PAGE_READONLY || p == PAGE_WRITECOPY ||
          p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE ||
          p == PAGE_EXECUTE_WRITECOPY);
}

// Write-combined (GPU-visible) memory is uncached; plain copies crawl at ~50 MB/s.
// Streaming loads read it a cache line at a time. Returns false if the page went away.
bool StreamCopy(std::uint8_t *to, std::uintptr_t from, std::size_t bytes)
{
  __try
  {
    _mm_mfence();
    for(std::size_t i = 0; i + 16 <= bytes; i += 16)
      _mm_storeu_si128(reinterpret_cast<__m128i *>(to + i),
                       _mm_stream_load_si128(reinterpret_cast<__m128i *>(from + i)));
    return true;
  }
  __except(EXCEPTION_EXECUTE_HANDLER)
  {
    return false;
  }
}

// The live camera is only in GPU-visible memory; copies elsewhere are leftovers.
// gpuOnly skips those and makes the scan faster.
std::vector<Candidate> ScanCandidates(bool gpuOnly = false)
{
  std::vector<Candidate> found;
  SYSTEM_INFO si{};
  GetSystemInfo(&si);
  auto address = reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress);
  const auto maximum = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);
  std::vector<std::uint8_t> buffer(kReadChunkBytes + kBlockBytes);
  while(address < maximum && found.size() < kMaxCandidates)
  {
    MEMORY_BASIC_INFORMATION info{};
    if(VirtualQuery(reinterpret_cast<const void *>(address), &info, sizeof(info)) != sizeof(info))
      break;
    const auto start = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
    const auto end = start + info.RegionSize;
    if(end <= address)
      break;
    const bool gpu = (info.Protect & PAGE_WRITECOMBINE) != 0;
    if(IsReadable(info) && (gpu || !gpuOnly) && info.RegionSize >= kProjectionBytes)
    {
      std::uintptr_t cursor = start;
      while(cursor < end && found.size() < kMaxCandidates)
      {
        const auto amount = static_cast<std::size_t>(
            std::min<std::uintptr_t>(kReadChunkBytes, end - cursor));
        SIZE_T bytesRead = 0;
        if(gpu)
          bytesRead = StreamCopy(buffer.data(), cursor, amount) ? amount : 0;
        else
          ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(cursor),
                            buffer.data(), amount, &bytesRead);
        if(bytesRead < kProjectionBytes)
        {
          cursor += 0x1000;
          continue;
        }
        const auto available = static_cast<std::size_t>(bytesRead);
        for(std::size_t offset = 0;
            offset + kBlockBytes <= available && found.size() < kMaxCandidates; offset += 4)
        {
          // Cheap first test: the two fixed 1.0f fields rule out nearly every offset.
          constexpr std::uint32_t kOne = 0x3F800000u;
          std::uint32_t field = 0;
          std::memcpy(&field, buffer.data() + offset + 12, sizeof(field));
          if(field != kOne)
            continue;
          std::memcpy(&field, buffer.data() + offset + 44, sizeof(field));
          if(field != kOne || !HasProjectionSignature(buffer.data() + offset))
            continue;
          Candidate c;
          if(CandidateFromBytes(cursor + offset, buffer.data() + offset, c))
            found.push_back(c);
        }
        if(amount == 0 || cursor + amount >= end)
          break;
        cursor += amount - std::min<std::size_t>(amount, kBlockBytes); // stays 16-byte aligned
      }
    }
    address = end;
  }
  return found;
}

std::vector<Candidate> ReadCandidatesAtAddresses(const std::vector<Candidate> &references)
{
  std::vector<Candidate> current;
  current.reserve(references.size());
  for(const Candidate &reference : references)
  {
    std::array<std::uint8_t, kBlockBytes> bytes{};
    SIZE_T read = 0;
    if(ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(reference.block),
                         bytes.data(), bytes.size(), &read) == FALSE || read != bytes.size())
      continue;
    Candidate candidate;
    if(CandidateFromBytes(reference.block, bytes.data(), candidate))
      current.push_back(candidate);
  }
  return current;
}
std::vector<Candidate> SelectLargestGroup(const std::vector<Candidate> &candidates,
                                          Candidate &selected)
{
  std::map<GroupKey, std::size_t> indices;
  std::vector<std::vector<Candidate>> groups;
  for(const Candidate &candidate : candidates)
  {
    const auto [it, inserted] = indices.try_emplace(MakeGroupKey(candidate), groups.size());
    if(inserted)
      groups.emplace_back();
    groups[it->second].push_back(candidate);
  }
  if(groups.empty())
    return {};
  std::size_t best = 0;
  for(std::size_t i = 1; i < groups.size(); ++i)
    if(groups[i].size() > groups[best].size())
      best = i;
  const auto lowest = std::min_element(groups[best].begin(), groups[best].end(),
                                       [](const Candidate &a, const Candidate &b) {
                                         return a.block < b.block;
                                       });
  selected = *lowest;
  selected.groupSize = static_cast<std::uint32_t>(groups[best].size());
  return groups[best];
}
bool PoseChanged(const Candidate &before, const Candidate &after, float minimumDelta)
{
  constexpr std::array<int, 9> rotation = {0,1,2,4,5,6,8,9,10};
  double rotationDeltaSquared = 0.0;
  for(const int index : rotation)
  {
    const double delta = static_cast<double>(after.view[index]) - before.view[index];
    rotationDeltaSquared += delta * delta;
  }
  const double dx = static_cast<double>(after.world[12]) - before.world[12];
  const double dy = static_cast<double>(after.world[13]) - before.world[13];
  const double dz = static_cast<double>(after.world[14]) - before.world[14];
  const double eyeDeltaSquared = dx * dx + dy * dy + dz * dz;
  return rotationDeltaSquared >= static_cast<double>(minimumDelta) * minimumDelta &&
         eyeDeltaSquared <= static_cast<double>(kMaxEyeDelta) * kMaxEyeDelta;
}
void FinishScan(ScanPurpose purpose)
{
  if(purpose == ScanPurpose::ReferencePose)
  {
    const auto scanned = ScanCandidates();
    std::lock_guard<std::mutex> lock(g_Mutex);
    g_ReferenceCandidates = scanned;
    g_Status = scanned.empty()
                   ? "No candidates found. Try again in a 3D scene."
                   : "First pose saved. Look up, then capture the second pose.";
    g_Scanning.store(false, std::memory_order_release);
    return;
  }

  std::vector<Candidate> references;
  {
    std::lock_guard<std::mutex> lock(g_Mutex);
    references = g_ReferenceCandidates;
  }
  const auto current = ReadCandidatesAtAddresses(references);
  std::unordered_map<std::uintptr_t, const Candidate *> beforeByAddress;
  beforeByAddress.reserve(references.size());
  for(const Candidate &candidate : references)
    beforeByAddress.emplace(candidate.block, &candidate);

  std::vector<Candidate> changed;
  changed.reserve(current.size());
  for(const Candidate &candidate : current)
  {
    const auto found = beforeByAddress.find(candidate.block);
    if(found != beforeByAddress.end() &&
       PoseChanged(*found->second, candidate, kMinRotationDelta))
      changed.push_back(candidate);
  }

  Candidate selected;
  auto verifiedGroup = SelectLargestGroup(changed, selected);
  std::lock_guard<std::mutex> lock(g_Mutex);
  if(verifiedGroup.empty())
    g_Status = "No moving camera group matched. Keep position still and retry the second pose.";
  else
  {
    g_TrackingCandidates = std::move(verifiedGroup);
    g_Candidates = {selected};
    g_LastGroupCheck = std::chrono::steady_clock::now();
    g_ReferenceCandidates.clear();
    g_Status = "Two-pose camera verification passed";
  }
  g_Scanning.store(false, std::memory_order_release);
}
void StartScan(ScanPurpose purpose)
{
  if(g_Scanning.exchange(true, std::memory_order_acq_rel))
    return;
  if(g_Worker.joinable())
    g_Worker.join();
  {
    std::lock_guard<std::mutex> lock(g_Mutex);
    g_Status = purpose == ScanPurpose::ReferencePose
                   ? "Capturing first camera pose..."
                   : "Capturing second pose from saved addresses...";
  }
  g_Worker = std::thread(FinishScan, purpose);
}
} // namespace

namespace
{
std::vector<Candidate> g_Scanned; // result of ScanInBackground(), picked up by Follow()

bool NearAny(const Candidate &c, const std::vector<std::array<float, 3>> &points, float radius)
{
  return std::any_of(points.begin(), points.end(), [&](const auto &p) {
    const float dx = c.world[12] - p[0], dy = c.world[13] - p[1], dz = c.world[14] - p[2];
    return dx * dx + dy * dy + dz * dz <= radius * radius;
  });
}
} // namespace

void ScanInBackground()
{
  if(g_Scanning.exchange(true, std::memory_order_acq_rel))
    return;
  if(g_Worker.joinable())
    g_Worker.join();
  // Takes a few seconds, so keep it off the render thread.
  g_Worker = std::thread([] {
    auto found = ScanCandidates(true);
    std::lock_guard<std::mutex> lock(g_Mutex);
    g_Status = "Scan found " + std::to_string(found.size()) + " camera blocks";
    g_Scanned = std::move(found);
    g_Scanning.store(false, std::memory_order_release);
  });
}

std::optional<Candidate> Follow(const std::vector<std::array<float, 3>> &points, float radius)
{
  // Render thread only: every known block with the content seen last frame.
  static std::vector<Candidate> known;
  static std::optional<Candidate> current;

  // The player respawned or teleported: do not keep drawing with the old camera.
  if(current && !NearAny(*current, points, radius))
    current.reset();
  {
    std::lock_guard<std::mutex> lock(g_Mutex);
    if(!g_Scanned.empty())
    {
      // A new scan replaces the old addresses. Start from the largest group near a
      // player; the loop below corrects it as soon as the camera moves.
      known = std::move(g_Scanned);
      g_Scanned.clear();
      std::vector<Candidate> close;
      std::copy_if(known.begin(), known.end(), std::back_inserter(close),
                   [&](const Candidate &c) { return NearAny(c, points, radius); });
      Candidate selected;
      if(!current && !SelectLargestGroup(close, selected).empty())
        current = selected;
    }
  }
  // Old copies stay in memory and can outnumber the live one while moving, so only
  // blocks rewritten since the previous frame may replace the current camera.
  std::vector<Candidate> changed;
  for(Candidate &old : known)
  {
    std::array<std::uint8_t, kBlockBytes> bytes{};
    SIZE_T read = 0;
    Candidate now;
    if(ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(old.block), bytes.data(),
                         bytes.size(), &read) == FALSE || read != bytes.size() ||
       !CandidateFromBytes(old.block, bytes.data(), now))
      continue;
    if(now.view == old.view && now.world == old.world && now.projection == old.projection)
      continue;
    old = now;
    if(NearAny(now, points, radius))
      changed.push_back(now);
  }
  // Nothing changed means the camera stood still, so the last result is still right.
  Candidate selected;
  if(!SelectLargestGroup(changed, selected).empty())
    current = selected;
  return current;
}

void CaptureFirstPose() { StartScan(ScanPurpose::ReferencePose); }

void CaptureSecondPose()
{
  {
    std::lock_guard<std::mutex> lock(g_Mutex);
    if(g_ReferenceCandidates.empty())
    {
      g_Status = "Capture the first pose before the second pose.";
      return;
    }
  }
  StartScan(ScanPurpose::ConfirmPose);
}

void Clear()
{
  if(g_Scanning.load(std::memory_order_acquire))
    return;
  if(g_Worker.joinable())
    g_Worker.join();
  std::lock_guard<std::mutex> lock(g_Mutex);
  g_Candidates.clear();
  g_ReferenceCandidates.clear();
  g_TrackingCandidates.clear();
  g_LastGroupCheck = {};
  g_Status = "Idle";
}
bool Capturing() { return g_Scanning.load(std::memory_order_acquire); }

std::string Status()
{
  std::lock_guard<std::mutex> lock(g_Mutex);
  return g_Status;
}

void Shutdown()
{
  if(g_Worker.joinable())
    g_Worker.join();
}

std::vector<Candidate> Snapshot()
{
  bool checkGroup = false;
  Candidate cached;
  std::vector<Candidate> tracked;
  {
    std::lock_guard<std::mutex> lock(g_Mutex);
    const auto now = std::chrono::steady_clock::now();
    checkGroup = now - g_LastGroupCheck >= std::chrono::milliseconds(250);
    if(checkGroup)
      g_LastGroupCheck = now;
    tracked = g_TrackingCandidates;
    if(!g_Candidates.empty())
      cached = g_Candidates.front();
  }
  if(tracked.empty())
    return {};

  if(!checkGroup && cached.block != 0)
  {
    std::array<std::uint8_t, kBlockBytes> bytes{};
    SIZE_T read = 0;
    if(ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(cached.block),
                         bytes.data(), bytes.size(), &read) != FALSE &&
       read == bytes.size())
    {
      Candidate refreshed;
      if(CandidateFromBytes(cached.block, bytes.data(), refreshed))
      {
        refreshed.groupSize = cached.groupSize;
        return {refreshed};
      }
    }
    checkGroup = true;
  }

  std::vector<Candidate> valid;
  valid.reserve(tracked.size());
  for(const Candidate &candidate : tracked)
  {
    std::array<std::uint8_t, kBlockBytes> bytes{};
    SIZE_T read = 0;
    if(ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(candidate.block),
                         bytes.data(), bytes.size(), &read) != FALSE &&
       read == bytes.size())
    {
      Candidate refreshed;
      if(CandidateFromBytes(candidate.block, bytes.data(), refreshed))
        valid.push_back(refreshed);
    }
  }

  Candidate selected;
  auto currentGroup = SelectLargestGroup(valid, selected);
  if(currentGroup.empty())
  {
    std::lock_guard<std::mutex> lock(g_Mutex);
    g_Status = "Verified camera addresses are currently unreadable. Capture both poses again.";
    return {};
  }
  {
    std::lock_guard<std::mutex> lock(g_Mutex);
    g_Candidates = {selected};
  }
  return {selected};
}} // namespace camera_capture
