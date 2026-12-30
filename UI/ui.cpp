#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
#include <windows.h>

#include "ui.h"

#include "d3d11hooks.h"
#include "imgui.h"
#include "utilities/fonts.hpp"
#include "injector/ini_file.h"


#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <exception>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <array>
#include <optional>
#include "position_chart.hpp"
#include "camera_capture.hpp"
#include "world_markers.hpp"
// =============================================================================
// ImGui overlay window
//
// Everything below is pure UI: the ImGui context, the window layout, the log
// panel and the visibility state. d3d11hooks.cpp only hands over a FrameInfo
// snapshot each frame, so changing the menu never means touching hook code.
// =============================================================================
#include "node_viewer.hpp"
#include "debug_client.hpp"
namespace {
node_viewer::Viewer g_Viewer;
debug_client::Client g_DebugClient;
char g_DebugHost[128] = "127.0.0.1";
int g_DebugPort = 3727;
enum class DebugPage { Lobby, Matches };
DebugPage g_DebugPage = DebugPage::Lobby;
DebugPage g_SubscribedPage = DebugPage::Lobby;
bool g_Visible = true;
bool g_InspectorOpen = false;
bool g_NodeViewerOpen = false;
std::uint64_t g_InspectedEntity = 0;
std::uint64_t g_ViewerEntity = 0;
std::optional<debug_client::PlayerScript> g_PreviousScript;
std::uint64_t g_LastScriptRevision = 0;
std::unordered_map<std::string, double> g_ChangedVariableUntil;
std::string g_InspectedMatch;
bool g_ShowDemoWindow = false;
bool g_ObservationMode = false;

std::unordered_map<std::uint64_t, position_chart::History> g_PositionHistory;
std::string g_PositionHistoryMatch;
std::uint32_t g_LastPositionTick = 0;
bool g_WorldMarkers = false;
bool g_XyzChartOpen = false;
std::uint64_t g_XyzChartEntity = 0;
position_chart::Chart g_XyzChart;


  void ClearScriptInspectorState()
  {
    g_InspectedEntity = 0;
    g_ViewerEntity = 0;
    g_PreviousScript.reset();
    g_ChangedVariableUntil.clear();
    g_NodeViewerOpen = false;
  }

  void ReturnToMatchActors()
  {
    const std::string matchId = g_InspectedMatch;
    ClearScriptInspectorState();
    if (!matchId.empty())
      g_DebugClient.SubscribeMatch(matchId);
    else if (g_DebugPage == DebugPage::Matches)
      g_DebugClient.SubscribeMatches();
    else
      g_DebugClient.SubscribeLobby();
  }

void ResetPositionHistory()
{
  g_PositionHistory.clear();
  g_PositionHistoryMatch.clear();
  g_LastPositionTick = 0;
  g_XyzChartOpen = false;
  g_XyzChartEntity = 0;
  g_XyzChart = {};
}

void RecordPositionHistory(const debug_client::MatchDetail &detail)
{
  if (g_PositionHistoryMatch != detail.id || detail.tick < g_LastPositionTick) {
    ResetPositionHistory();
    g_PositionHistoryMatch = detail.id;
  }
  g_LastPositionTick = detail.tick;
  for (const auto &actor : detail.actors)
    position_chart::Record(g_PositionHistory[actor.entity], {detail.tick, {actor.x, actor.y, actor.z}});
  for (const auto &row : detail.entities)
    position_chart::Record(g_PositionHistory[row.entity], {detail.tick, {row.x, row.y, row.z}});
  // Short-lived deployables can produce many IDs. Keep a departed object only
  // while its last trace is still open for inspection.
  std::erase_if(g_PositionHistory, [&](const auto &entry) {
    return entry.second.back().tick != detail.tick && (!g_XyzChartOpen || entry.first != g_XyzChartEntity);
  });
}

ImGuiWindowFlags DebuggerWindowFlags()
{
  return g_ObservationMode ? ImGuiWindowFlags_NoInputs : 0;
}

void DrawXyzChart()
{
  if (!g_XyzChartOpen) return;
  const auto it = g_PositionHistory.find(g_XyzChartEntity);
  if (it == g_PositionHistory.end() || it->second.empty()) return;
  const bool live = g_DebugClient.detail() && it->second.back().tick == g_LastPositionTick;
  ImGui::SetNextWindowSize(ImVec2(900, 540), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowBgAlpha(g_ObservationMode ? 0.04f : 1.0f);
  if (ImGui::Begin("XYZ position history", &g_XyzChartOpen, DebuggerWindowFlags())) {
    ImGui::Text("Server position  |  Entity %08llX", static_cast<unsigned long long>(g_XyzChartEntity));
    if (!live) {
      ImGui::SameLine();
      ImGui::TextDisabled("No live match data");
    }
    g_XyzChart.Draw(it->second);
    if (live && g_XyzChartOpen && g_XyzChart.fast && !g_XyzChart.paused)
      g_DebugClient.RequestMatchSample();
  }
  ImGui::End();
}

const debug_client::ScriptVariable *FindVariable(
    const std::vector<debug_client::ScriptVariable> &variables, std::uint32_t id) {
  for (const auto &variable : variables)
    if (variable.id == id) return &variable;
  return nullptr;
}

void RecordVariableChanges(const debug_client::PlayerScript &script, double now) {
  if (g_PreviousScript && g_PreviousScript->entity != script.entity) {
    g_PreviousScript.reset();
    g_ChangedVariableUntil.clear();
  }
  if (g_PreviousScript) {
    for (const auto &variable : script.variables) {
      const auto *previous = FindVariable(g_PreviousScript->variables, variable.id);
      if (previous && (previous->value != variable.value || previous->resolved != variable.resolved))
        g_ChangedVariableUntil["entity/" + std::to_string(variable.id)] = now + 1.0;
    }
    for (const auto &instance : script.instances) {
      const auto previousInstance = std::find_if(g_PreviousScript->instances.begin(),
          g_PreviousScript->instances.end(), [&](const auto &candidate) {
            return candidate.id == instance.id && candidate.graph == instance.graph;
          });
      if (previousInstance == g_PreviousScript->instances.end()) continue;
      for (const auto &variable : instance.variables) {
        const auto *previous = FindVariable(previousInstance->variables, variable.id);
        if (previous && (previous->value != variable.value || previous->resolved != variable.resolved))
          g_ChangedVariableUntil["instance/" + std::to_string(instance.id) + "/" +
                                 std::to_string(variable.id)] = now + 1.0;
      }
    }
  }
  g_PreviousScript = script;
}

std::unordered_set<std::string> ActiveVariableHighlights(double now) {
  std::unordered_set<std::string> active;
  for (auto it = g_ChangedVariableUntil.begin(); it != g_ChangedVariableUntil.end();) {
    if (it->second <= now) it = g_ChangedVariableUntil.erase(it);
    else { active.insert(it->first); ++it; }
  }
  return active;
}

void DrawLog(const std::vector<overlay_ui::LogEntry> &log) {
  ImGui::BeginChild("##hook_log", ImVec2(0, 150), ImGuiChildFlags_Borders,
                    ImGuiWindowFlags_HorizontalScrollbar);

  for (const overlay_ui::LogEntry &line : log) {
    ImVec4 color(0.80f, 0.85f, 0.90f, 1.0f);
    if (line.level == overlay_ui::LogLevel_Warning)
      color = ImVec4(1.00f, 0.80f, 0.30f, 1.0f);
    else if (line.level == overlay_ui::LogLevel_Error)
      color = ImVec4(1.00f, 0.45f, 0.45f, 1.0f);
    ImGui::TextColored(color, "%s", line.text.c_str());
  }
  if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
    ImGui::SetScrollHereY(1.0f);
  ImGui::EndChild();
}

void DrawMatches() {
  ImGui::SeparatorText("Active matches");
  if (!g_DebugClient.supports_detail())
    ImGui::TextDisabled("Update the server to inspect individual matches.");
  if (g_DebugClient.matches_truncated())
    ImGui::TextDisabled("Showing the first %zu matches", g_DebugClient.matches().size());
  if (g_DebugClient.matches().empty()) {
    ImGui::TextDisabled("No active matches");
    return;
  }
  if (!ImGui::BeginTable("##matches", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                                      ImGuiTableFlags_ScrollY, ImVec2(0, -1)))
    return;
  ImGui::TableSetupScrollFreeze(0, 1);
  ImGui::TableSetupColumn("Map");
  ImGui::TableSetupColumn("Match ID", ImGuiTableColumnFlags_WidthStretch, 2.0f);
  ImGui::TableSetupColumn("##action", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Inspect  ").x);
  ImGui::TableHeadersRow();
  std::string selected;
  for (const auto &match : g_DebugClient.matches()) {
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(match.name.c_str());
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Map ID: %s", match.map.c_str());
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(match.id.c_str());
    ImGui::TableNextColumn();
    ImGui::PushID(match.id.c_str());
    ImGui::BeginDisabled(!g_DebugClient.supports_detail());
    if (ImGui::SmallButton("Inspect"))
      selected = match.id;
    ImGui::EndDisabled();
    ImGui::PopID();
  }
  ImGui::EndTable();
  if (!selected.empty()) {
    g_InspectorOpen = true;
    g_DebugClient.SubscribeMatch(selected);
  }
}

void DrawPositionButton(std::uint64_t entity) {
  ImGui::PushID(static_cast<int>(entity));
  if (ImGui::SmallButton("XYZ")) {
    if (!g_XyzChartOpen || g_XyzChartEntity != entity) g_XyzChart = {};
    g_XyzChartEntity = entity;
    g_XyzChartOpen = true;
  }
  if (ImGui::IsItemHovered()) ImGui::SetTooltip("Show X/Y/Z values over tick");
  ImGui::PopID();
}

void DrawWorldEntities(const debug_client::MatchDetail &detail) {
  static ImGuiTextFilter filter;
  filter.Draw("Filter##world_entities", ImGui::GetFontSize() * 12);
  if (ImGui::IsItemHovered()) ImGui::SetTooltip("Name, type, entity ID, owner or definition");
  if (detail.entities.empty()) {
    ImGui::TextDisabled("No pets or deployables in this snapshot.");
    return;
  }
  const float unit = ImGui::CalcTextSize("0").x;
  const auto flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollX |
                     ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingFixedFit;
  if (!ImGui::BeginTable("##world_entities", 7, flags, ImVec2(0, -1))) return;
  ImGui::TableSetupScrollFreeze(1, 1);
  ImGui::TableSetupColumn("Object", ImGuiTableColumnFlags_WidthFixed, unit * 19);
  ImGui::TableSetupColumn("Entity", ImGuiTableColumnFlags_WidthFixed, unit * 10);
  ImGui::TableSetupColumn("Owner", ImGuiTableColumnFlags_WidthFixed, unit * 10);
  ImGui::TableSetupColumn("Team", ImGuiTableColumnFlags_WidthFixed, unit * 5);
  ImGui::TableSetupColumn("Health", ImGuiTableColumnFlags_WidthFixed, unit * 12);
  ImGui::TableSetupColumn("Position (X, Y, Z)", ImGuiTableColumnFlags_WidthFixed, unit * 29);
  ImGui::TableSetupColumn("Definition", ImGuiTableColumnFlags_WidthFixed, unit * 18);
  ImGui::TableHeadersRow();
  bool shown = false;
  for (const auto &row : detail.entities) {
    char ids[64];
    std::snprintf(ids, sizeof(ids), "%08X %08X %016llX", row.entity, row.owner,
                  static_cast<unsigned long long>(row.definition));
    if (filter.IsActive() && !filter.PassFilter((row.name + " " + row.kind + " " + ids).c_str())) continue;
    shown = true;
    ImGui::TableNextColumn();
    ImGui::TextColored(ImVec4(.48f, .81f, 1, 1), "%s", row.name.empty() ? row.kind.c_str() : row.name.c_str());
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s%s%s", row.name.c_str(), row.name.empty() ? "" : "  |  ", row.kind.c_str());
    if (!row.name.empty()) ImGui::TextDisabled("%s", row.kind.c_str());
    ImGui::TableNextColumn();
    ImGui::Text("%08X", row.entity);
    DrawPositionButton(row.entity);
    ImGui::TableNextColumn();
    ImGui::Text("%08X", row.owner);
    if (row.parent) {
      ImGui::TextDisabled("%08X", *row.parent);
      if (ImGui::IsItemHovered()) ImGui::SetTooltip("Parent or attachment");
    }
    ImGui::TableNextColumn();
    ImGui::Text("%u", row.team);
    ImGui::TableNextColumn();
    if (row.health && row.maxHealth) ImGui::Text("%.0f / %.0f", *row.health, *row.maxHealth);
    else if (row.health) ImGui::Text("%.1f", *row.health);
    else ImGui::TextDisabled("--");
    ImGui::TableNextColumn();
    ImGui::Text("%.3f, %.3f, %.3f", row.x, row.y, row.z);
    ImGui::TableNextColumn();
    ImGui::TextDisabled("%016llX", static_cast<unsigned long long>(row.definition));
  }
  if (!shown) {
    ImGui::TableNextColumn();
    ImGui::TextDisabled("No matches");
  }
  ImGui::EndTable();
}

void DrawMatchDetail(const debug_client::MatchDetail &detail) {
  ImGui::SeparatorText("Match details");
  for (const auto &match : g_DebugClient.matches())
    if (match.id == detail.id)
      ImGui::Text("%s  |  %s", match.name.c_str(), match.id.c_str());
  const bool actors = ImGui::RadioButton("Actors", !detail.entitiesOnly);
  ImGui::SameLine();
  ImGui::BeginDisabled(!g_DebugClient.supports_entities());
  const bool entities = ImGui::RadioButton("Entities", detail.entitiesOnly);
  ImGui::EndDisabled();
  if (!g_DebugClient.supports_entities() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    ImGui::SetTooltip("Update the server to list pets and deployables.");
  if ((actors && detail.entitiesOnly) || (entities && !detail.entitiesOnly)) {
    ResetPositionHistory();
    g_DebugClient.SubscribeMatch(detail.id, entities);
    return; // SubscribeMatch invalidates detail.
  }
  ImGui::SameLine();
  ImGui::TextDisabled("Tick %u  |  %zu %s%s", detail.tick,
      detail.entitiesOnly ? detail.entities.size() : detail.actors.size(),
      detail.entitiesOnly ? "entities" : "actors", detail.truncated ? " (truncated)" : "");
  if (detail.entitiesOnly) {
    DrawWorldEntities(detail);
    return;
  }
  if (!g_DebugClient.supports_script_inspection())
    ImGui::TextDisabled("Server does not expose live player StateScript snapshots.");
  if (detail.actors.empty()) {
    ImGui::TextDisabled("No players or bots in this snapshot");
    return;
  }
  std::uint64_t inspectEntity = 0;
  if (!ImGui::BeginTable("##actors", 8, ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                                      ImGuiTableFlags_ScrollY, ImVec2(0, -1)))
    return;
  ImGui::TableSetupScrollFreeze(0, 1);
  ImGui::TableSetupColumn("Entity", ImGuiTableColumnFlags_WidthStretch, 1.25f);
  ImGui::TableSetupColumn("Type");
  ImGui::TableSetupColumn("Team");
  ImGui::TableSetupColumn("State");
  ImGui::TableSetupColumn("Health", ImGuiTableColumnFlags_WidthStretch, 1.5f);
  ImGui::TableSetupColumn("Position (X, Y, Z)", ImGuiTableColumnFlags_WidthStretch, 2.5f);
  ImGui::TableSetupColumn("Position graph");
  ImGui::TableSetupColumn("StateScript");
  ImGui::TableHeadersRow();
  for (const auto &actor : detail.actors) {
    ImGui::TableNextColumn();
    ImGui::Text("%08llX", static_cast<unsigned long long>(actor.entity));
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(actor.isPlayer ? "Player" : "Bot");
    ImGui::TableNextColumn();
    ImGui::Text("%d", actor.team);
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(actor.alive ? "Alive" : "Dead");
    ImGui::TableNextColumn();
    if (actor.health && actor.maxHealth)
      ImGui::Text("%.1f / %.1f", *actor.health, *actor.maxHealth);
    else if (actor.health)
      ImGui::Text("%.1f", *actor.health);
    else
      ImGui::TextDisabled("--");
    ImGui::TableNextColumn();
    ImGui::Text("%.1f, %.1f, %.1f", actor.x, actor.y, actor.z);
    ImGui::TableNextColumn();
    DrawPositionButton(actor.entity);
    ImGui::TableNextColumn();
    ImGui::BeginDisabled(!actor.isPlayer || !g_DebugClient.supports_script_inspection());
    ImGui::PushID(static_cast<int>(actor.entity));
    if (ImGui::SmallButton("Inspect")) inspectEntity = actor.entity;
    ImGui::PopID();
    ImGui::EndDisabled();
  }
  ImGui::EndTable();
  if (inspectEntity) {
    g_InspectedEntity = inspectEntity;
    g_ViewerEntity = 0;
    g_InspectedMatch = detail.id;
    g_DebugClient.SubscribePlayerScript(detail.id, inspectEntity);
  }
}

void DrawScriptInstance(const debug_client::ScriptInstance &instance,
                        const debug_client::PlayerScript &script, int depth) {
  if (depth > 32) return;
  const auto label = "Graph 0x" + [&] {
    char id[16]{}; std::snprintf(id, sizeof(id), "%04X", instance.graph); return std::string(id);
  }() + "  |  instance " + std::to_string(instance.id);
  const bool open = ImGui::TreeNodeEx(reinterpret_cast<void *>(static_cast<std::uintptr_t>(instance.id) + 1),
                                      ImGuiTreeNodeFlags_SpanAvailWidth, "%s", label.c_str());
  if (!open) return;
  if (instance.parentInstance)
    ImGui::TextDisabled("Mounted from instance %u, state %u", *instance.parentInstance,
                        instance.parentState.value_or(0));
  if (instance.activeStates.empty()) ImGui::TextDisabled("No active states in this snapshot");
  else {
    ImGui::TextUnformatted("Active states");
    for (const auto &state : instance.activeStates)
      ImGui::BulletText("node %u  %s  activation %u  started %llums", state.raw,
                        state.kind.c_str(), state.activation,
                        static_cast<unsigned long long>(state.startMs));
  }
  std::size_t observed = 0;
  for (const auto &site : script.observations) if (site.graph == instance.graph) ++observed;
  ImGui::Text("Observed nodes: %zu%s", observed, instance.statesTruncated ? " (states truncated)" : "");
  std::vector<int> graphItems;
  for (const auto &site : script.observations)
    if (site.graph == instance.graph) graphItems.push_back(static_cast<int>(site.node));
  if (ImGui::SmallButton("Open graph in StateScript viewer")) {
    if (g_Viewer.SelectGraph(instance.graph, graphItems)) g_NodeViewerOpen = true;
    else ImGui::SetTooltip("The local graph database does not contain this graph.");
  }
  if (observed) {
    ImGui::Indent();
    for (const auto &site : script.observations) {
      if (site.graph != instance.graph) continue;
      ImGui::BulletText("node %u%s", site.node,
                        site.clientScopeSkipped ? "  (client scope skipped on server)" : "");
    }
    ImGui::Unindent();
  }
  for (const auto &child : script.instances)
    if (child.parentInstance && *child.parentInstance == instance.id)
      DrawScriptInstance(child, script, depth + 1);
  ImGui::TreePop();
}

void DrawPlayerScript(const debug_client::PlayerScript &script) {
  ImGui::SeparatorText("Mounted StateScript graphs");
  ImGui::Text("Player entity %08llX  |  VM time %llums",
              static_cast<unsigned long long>(script.entity),
              static_cast<unsigned long long>(script.nowMs));
  ImGui::TextDisabled("Observed nodes are unique graph/node sites seen since this VM started. Active states are current.");
  if (script.observationsTruncated || script.instancesTruncated)
    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.25f, 1.0f), "Snapshot is truncated. Some graph or node records may be missing.");
  if (script.instances.empty()) {
    ImGui::TextDisabled("No mounted graph instances were reported.");
    return;
  }
  for (const auto &instance : script.instances)
    if (!instance.parentInstance) DrawScriptInstance(instance, script, 0);
}

void DrawCameraCapture()
{
  static camera_capture::Candidate lastCamera{};
  static bool hasLastCamera = false;

  ImGui::Checkbox("Show actor positions in the world", &g_WorldMarkers);
  ImGui::SameLine();
  ImGui::TextDisabled("%s", world_markers::Status());
  ImGui::Separator();

  ImGui::TextWrapped("Keep position still. Capture once looking down, then look up and capture again.");
  if (ImGui::Button("1. Capture looking down"))
    camera_capture::CaptureFirstPose();
  ImGui::SameLine();
  if (ImGui::Button("2. Capture looking up"))
    camera_capture::CaptureSecondPose();
  ImGui::SameLine();
  if (ImGui::Button("Clear camera")) {
    camera_capture::Clear();
    hasLastCamera = false;
  }
  ImGui::TextDisabled("%s", camera_capture::Status().c_str());

  const auto cameras = camera_capture::Snapshot();
  if (!cameras.empty()) {
    lastCamera = cameras.front();
    hasLastCamera = true;
  }
  if (!hasLastCamera) {
    ImGui::TextDisabled("Capture both poses in a 3D scene.");
    return;
  }

  ImGui::Text("Block 0x%llX  |  verified copies %u",
              static_cast<unsigned long long>(lastCamera.block), lastCamera.groupSize);
  ImGui::Text("Camera transform (world)");
  for (int row = 0; row < 4; ++row) {
    const int i = row * 4;
    ImGui::Text("[ % .3f  % .3f  % .3f  % .3f ]",
                lastCamera.world[i], lastCamera.world[i + 1],
                lastCamera.world[i + 2], lastCamera.world[i + 3]);
  }
}
void DrawRemoteDebugger(const overlay_ui::FrameInfo &info,
                        const std::vector<overlay_ui::LogEntry> &log) {
  g_DebugClient.Pump(RecordPositionHistory);
  if (!g_DebugClient.connected() && !g_PositionHistoryMatch.empty()) ResetPositionHistory();
  if (g_DebugClient.script_revision() != g_LastScriptRevision) {
    g_LastScriptRevision = g_DebugClient.script_revision();
    if (g_DebugClient.player_script()) {
      const auto &script = *g_DebugClient.player_script();
      if (g_InspectedEntity != 0 && script.entity != g_InspectedEntity)
        ReturnToMatchActors();
      else
        RecordVariableChanges(script, ImGui::GetTime());
    } else {
      g_PreviousScript.reset();
      g_ChangedVariableUntil.clear();
      if (g_InspectedEntity != 0)
        ReturnToMatchActors();
      else {
        g_ViewerEntity = 0;
        g_NodeViewerOpen = false;
      }
    }
  }
  if (g_DebugClient.player_script() &&
      g_DebugClient.player_script()->entity != g_ViewerEntity) {
    const auto *script = &*g_DebugClient.player_script();
    g_ViewerEntity = script->entity;
    for (const auto &instance : script->instances) {
      if (instance.parentInstance) continue;
      std::vector<int> graphItems;
      for (const auto &site : script->observations)
        if (site.graph == instance.graph) graphItems.push_back(static_cast<int>(site.node));
      if (g_Viewer.SelectGraph(instance.graph, graphItems)) {
        g_NodeViewerOpen = true;
        break;
      }
    }
  }
  if (g_InspectorOpen && g_DebugClient.connected()) {
    bool open = true;
    ImGui::SetNextWindowSize(ImVec2(760.0f, 520.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(g_ObservationMode ? 0.04f : 1.0f);
    if (ImGui::Begin("Match Inspector", &open, DebuggerWindowFlags())) {
      const auto *script = g_DebugClient.player_script()
          ? &*g_DebugClient.player_script() : nullptr;
      const bool inspectingEntity = g_InspectedEntity != 0;
      const bool scriptMatchesEntity = script && script->entity == g_InspectedEntity;
      if (inspectingEntity) {
        if (ImGui::Button("Back to actors")) {
          ReturnToMatchActors();
        } else if (scriptMatchesEntity) {
          DrawPlayerScript(*script);
        } else {
          ImGui::TextDisabled("The inspected hero is no longer available. Returning to actors...");
        }
      } else if (g_DebugClient.detail())
        DrawMatchDetail(*g_DebugClient.detail());
      else
        ImGui::TextDisabled("%s", g_DebugClient.status().c_str());
    }
    ImGui::End();
    if (!open) {
      g_InspectorOpen = false;
      ResetPositionHistory();
      ClearScriptInspectorState();
      g_InspectedMatch.clear();
      if (g_DebugPage == DebugPage::Matches) g_DebugClient.SubscribeMatches();
    }
  }
  DrawXyzChart();
  ImGui::SetNextWindowSize(ImVec2(980.0f, 760.0f), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowPos(ImVec2(40.0f, 40.0f), ImGuiCond_FirstUseEver);
  bool visible = g_Visible;
  ImGui::SetNextWindowBgAlpha(g_ObservationMode ? 0.04f : 1.0f);
  const bool mainContentsVisible = ImGui::Begin("Made in Haven - Remote Debugger", &visible,
                                                 DebuggerWindowFlags());
  if (mainContentsVisible && ImGui::BeginTabBar("##debugger_tabs")) {
    if (ImGui::BeginTabItem("Debugger")) {
      ImGui::TextUnformatted("Remote debugger");
      if (g_DebugClient.connected()) {
        if (ImGui::Button("Disconnect")) {
          g_DebugClient.Disconnect();
          g_InspectorOpen = false;
          ClearScriptInspectorState();
          g_InspectedMatch.clear();
          ResetPositionHistory();
        }
        ImGui::SameLine();
        ImGui::Text("%s  |  %s", g_DebugHost, g_DebugClient.build().c_str());
      } else {
        ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Server address").x - ImGui::GetStyle().ItemInnerSpacing.x);
        ImGui::InputText("Server address", g_DebugHost, sizeof(g_DebugHost));
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("65535").x + 2 * ImGui::GetStyle().FramePadding.x + 12.0f);
        ImGui::InputInt("Port", &g_DebugPort, 0, 0);
        g_DebugPort = std::clamp(g_DebugPort, 1, 65535);
        if (ImGui::Button("Connect") && g_DebugClient.Connect(g_DebugHost, static_cast<std::uint16_t>(g_DebugPort))) {
          g_SubscribedPage = g_DebugPage;
          if (g_DebugPage == DebugPage::Lobby) g_DebugClient.SubscribeLobby();
          else g_DebugClient.SubscribeMatches();
        }
      }
      if (ImGui::RadioButton("Lobby", g_DebugPage == DebugPage::Lobby))
        g_DebugPage = DebugPage::Lobby;
      ImGui::SameLine();
      if (ImGui::RadioButton("Matches", g_DebugPage == DebugPage::Matches))
        g_DebugPage = DebugPage::Matches;
      if (g_DebugClient.connected() && g_SubscribedPage != g_DebugPage) {
        g_SubscribedPage = g_DebugPage;
        if (g_DebugPage == DebugPage::Lobby)
          g_DebugClient.SubscribeLobby();
        else
          g_DebugClient.SubscribeMatches();
      }
      ImGui::TextUnformatted(g_DebugClient.status().c_str());
      if (g_DebugClient.connected() && g_DebugPage == DebugPage::Lobby) {
        ImGui::SeparatorText("Lobby");
        ImGui::Text("Connected players: %d", g_DebugClient.lobby_players());
        ImGui::Text("Rooms: %d", static_cast<int>(g_DebugClient.rooms().size()));
        for (const auto &room : g_DebugClient.rooms())
          ImGui::BulletText("%s  [%s]  players=%d", room.name.c_str(), room.status.c_str(), room.players);
      } else if (g_DebugClient.connected()) {
        DrawMatches();
      }
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Camera Capture")) {
      DrawCameraCapture();
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Hook Diagnostics")) {
      ImGui::SeparatorText("Live hook-manager log");
      DrawLog(log);
      ImGui::Checkbox("Show the full ImGui demo window", &g_ShowDemoWindow);
      ImGui::Text("Frames: %llu  FPS: %.1f", info.frames, info.fps);
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }
  ImGui::End();
  g_Visible = visible;

  if (g_NodeViewerOpen) {
    bool viewerOpen = true;
    ImGui::SetNextWindowSize(ImVec2(1100.0f, 760.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(g_ObservationMode ? 0.04f : 1.0f);
    if (ImGui::Begin("StateScript Node Viewer", &viewerOpen, DebuggerWindowFlags())) {
      const auto changedVariables = ActiveVariableHighlights(ImGui::GetTime());
      g_Viewer.Draw(g_DebugClient.player_script() ? &*g_DebugClient.player_script() : nullptr,
                    &changedVariables, g_ObservationMode);
    }
    ImGui::End();
    if (!viewerOpen) g_NodeViewerOpen = false;
  }
}

float GetWindowScale(HWND hwnd)
{
  if (!hwnd)
    return 1.0f;

  // GetDpiForWindow 在较新 SDK 中可用；若需兼容更老的系统可动态获取或回退
  UINT dpi = GetDpiForWindow(hwnd);
  if (dpi == 0)
  {
    HDC hdc = GetDC(hwnd);
    if (hdc)
    {
      dpi = static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSX));
      ReleaseDC(hwnd, hdc);
    }
  }
  return dpi > 0 ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
}

} // namespace

namespace overlay_ui {
void Init() {
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();

  ImGuiIO &io = ImGui::GetIO();
  io.IniFilename = nullptr; // do not write imgui.ini into the game directory
  io.LogFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

  ImGui::StyleColorsDark();
  ImGui::GetStyle().WindowRounding = 4.0f;
  ImGui::GetStyle().FrameRounding = 3.0f;
  debugger_fonts::LoadChineseFont(io);
  float uiScale = ini_file::kDefaultUiScale;
  try {
    uiScale = ini_file::ViewerUiScale(ini_file::ViewerConfigPath(ini_file::ModuleDirectory()));
  } catch (const std::exception &error) {
    OutputDebugStringA(error.what());
    OutputDebugStringA("\n");
  }
  io.FontGlobalScale = GetWindowScale(d3d11hooks::GetGameWindow()) * uiScale;
  g_Viewer.Init();
}

void Shutdown() {
  camera_capture::Shutdown();
  if (ImGui::GetCurrentContext()) {
    g_Viewer.Shutdown();
    ImGui::DestroyContext();
  }
}

void Draw(const FrameInfo &info, const std::vector<LogEntry> &log) {
  world_markers::Draw(g_WorldMarkers, g_DebugHost, static_cast<std::uint16_t>(g_DebugPort));
  DrawRemoteDebugger(info, log);
}

bool Visible() { return g_Visible; }

void SetVisible(bool visible) { g_Visible = visible; }

void ToggleVisible() { g_Visible = !g_Visible; }

bool ObservationMode() { return g_ObservationMode; }
void ToggleObservationMode() { g_ObservationMode = !g_ObservationMode; }
} // namespace overlay_ui

// =============================================================================
// DLL entry point
// =============================================================================

// The injected DLL's entry point. The hook manager expects to be initialised
// once, as early as possible, and before the target creates its D3D11 device.
//
// - PROCESS_ATTACH: register the hook set. LibraryHooks::RegisterHooks() scans
//   all modules and installs the IAT hooks from d3d11hooks.cpp.
// - PROCESS_DETACH: `reserved` is non-null when the whole process is exiting;
//   in that case the process is about to die and touching D3D/ImGui is both
//   unnecessary and risky. A null `reserved` means FreeLibrary() while the
//   process keeps running, so restore our patches before the code disappears.
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  switch (reason) {
  case DLL_PROCESS_ATTACH:
    DisableThreadLibraryCalls(instance);
    d3d11hooks::Install();
    break;

  case DLL_PROCESS_DETACH:
    if (reserved == nullptr)
      d3d11hooks::Uninstall();
    break;

  default:
    break;
  }

  return TRUE;
}
