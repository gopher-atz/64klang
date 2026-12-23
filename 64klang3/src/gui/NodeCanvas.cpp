#include "NodeCanvas.h"
#include "NodeConfig.h"
#include "ImGuiPlugin.h"
#include "Widgets.h"
#include "ArpEditor.h"
#include "core/SynthController.h"
#include "misc/cpp/imgui_stdlib.h"
#include "version.h"    // generated at build time by cmake/StampVersion.cmake

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#endif

namespace K64GUI {

// ── Named color constants for edit panels and knobs ──────────────────────────
static constexpr ImU32 kColPanelBg      = IM_COL32(180, 180, 180, 255);
static constexpr ImU32 kColPanelHeader  = IM_COL32(160, 160, 165, 255);
// kColPanelBorder / kColPanelText / kColPanelDimText are defined in Widgets.h

static constexpr ImU32 kColCheckboxBg   = IM_COL32( 30,  30,  35, 255);
static constexpr ImU32 kColCheckboxRim  = IM_COL32(120, 120, 125, 255);
static constexpr ImU32 kColCheckmark    = IM_COL32(100, 200, 255, 255);
static constexpr ImU32 kColCloseBtnBg   = IM_COL32(200,  40,  40, 255);
static constexpr ImU32 kColResetBtnBg   = IM_COL32( 30,  90, 200, 255);
static constexpr ImU32 kColGhostWire    = IM_COL32(255,  50,  50, 200);
static constexpr float kCanvasGridStep  = 50.f;

static inline float snapWorldToGrid(float worldCoord)
{
    return std::round(worldCoord / kCanvasGridStep) * kCanvasGridStep;
}

static inline ImVec2 snapWorldPosToGrid(const ImVec2& worldPos)
{
    return ImVec2(snapWorldToGrid(worldPos.x), snapWorldToGrid(worldPos.y));
}

// ── Platform-agnostic Ctrl key query ─────────────────────────────────────────
static inline bool isCtrlHeld()
{
#ifdef _WIN32
    return (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
#else
    return ImGui::GetIO().KeyCtrl;
#endif
}

// ── Platform-agnostic Shift key query ────────────────────────────────────────
static inline bool isShiftHeld()
{
#ifdef _WIN32
    return (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
#else
    return ImGui::GetIO().KeyShift;
#endif
}

// Converts a GMDLS envelope time (seconds) to the ADSR internal raw value [0..1].
// Forward formula (mapping 1): ms = (norm^3 * 418381.824 + 1) / 44.1
// Inverse: norm = cbrt((seconds * 44100 - 1) / 418381.824)
static inline double adsrSecondsToRaw(float seconds)
{
    double samples = (double)seconds * 44100.0;
    double inside  = (samples - 1.0) / 418381.824;
    if (inside <= 0.0) return 0.0;
    return std::max(0.0, std::min(1.0, std::cbrt(inside)));
}

NodeCanvas::NodeCanvas() {}
NodeCanvas::~NodeCanvas() {}

// Scroll the canvas to center on a root node and update selection.
// channel == -1  → SynthRoot: center + select that node only (no recursion).
// channel 0..15 → ChannelRoot: center + recursively select (same as Shift+click).
void NodeCanvas::jumpToChannel(int channel)
{
    SynthController* sc = SynthController::instance();
    if (!sc) return;

    bool wantSynthRoot = (channel == -1);
    int n = sc->numGUINodes();
    for (DWORD _nodeID : sc->activeNodeIDs())
    {
        auto* gi = sc->guiNode(_nodeID);
        if (!gi) continue;
        int nodeType = gi->Node->id;
        bool match = wantSynthRoot ? (nodeType == SYNTHROOT_ID)
                                   : (nodeType == CHANNELROOT_ID && gi->FixedChannel == channel);
        if (!match)
            continue;

        int nodeID = (int)_nodeID;

        // Center the canvas on this node's center point.
        int   numIn        = effectiveInputCount(nodeID);
        bool  hasEditBtn   = nodeHasEditButton(nodeID);
        bool  hasChBtns    = (nodeType == CHANNELROOT_ID);
        float halfW        = kNodeWidth * 0.5f;
        float halfH        = nodeHeight(numIn, hasEditBtn, /*hasAddInput=*/false, hasChBtns) * 0.5f;
        float cx = (float)gi->X + halfW;
        float cy = (float)gi->Y + halfH;
        if (canvasSizeCache.x > 0 && canvasSizeCache.y > 0)
        {
            offsetX = canvasSizeCache.x / (2.f * zoom) - cx;
            offsetY = canvasSizeCache.y / (2.f * zoom) - cy;
        }

        // SynthRoot: select only that node.
        // ChannelRoot: recursively select it and all upstream inputs.
        selectedNodeIDs.clear();
        if (wantSynthRoot)
        {
            selectedNodeIDs.insert(nodeID);
        }
        else
        {
            std::unordered_set<int> visited;
            recursiveSelect(nodeID, visited);
        }
        bringMultipleToFront(selectedNodeIDs);
        syncSelectionToCore();
        return;
    }
}

// Pick the font whose loaded size is closest to the requested pixel size.
// Fonts[0] = 14 px (sharp at zoom ≤ 1.5×), Fonts[1] = 32 px (sharp at zoom ≥ 2×).
// Check if a gnInput() return value represents a real connection
// (not unwired constant0, not 0, not -1)
static bool isRealConnection(int srcID, SynthController* sc)
{
    if (srcID == 0 || srcID == -1)
        return false;
    if (sc && sc->constant0() && srcID == (int)sc->constant0()->valueOffset)
        return false;
    return true;
}

float NodeCanvas::nodeHeight(int numInputs, bool hasEditBtn, bool hasAddInput, bool hasChannelBtns) const
{
    float h = kHeaderHeight + (float)numInputs * kRowHeight;
    if (hasEditBtn)
        h += kEditButtonHeight;
    if (hasAddInput)
        h += kRowHeight; // "Add Input" pill row
    if (hasChannelBtns)
    {
        h += kEditButtonHeight * 2.f; // Load + Save channel buttons
        h += kRowHeight; // Channel name label (centered below buttons)
    }
    return h;
}

int NodeCanvas::effectiveInputCount(int guiIndex) const
{
    SynthController* sc = SynthController::instance();
    if (!sc) return 0;
    auto* gi = sc->guiNode((DWORD)guiIndex);
    if (!gi) return 0;
    // Input-category nodes (Midi CC, Constant, voice params) have no connectable
    // signal inputs — their numInputs stores Scale/mode constants, not wiring slots.
    int nt = gi->Node->id;
    if (nt == MIDISIGNAL_ID || (nt >= CONSTANT_ID && nt != (int)SIGNAL_VISUALIZER_ID))
        return 0;
    int maxSignals = sc->gnNodeMaxSignals((DWORD)guiIndex);
    // For non-variable-input nodes, maxSignals already excludes mode inputs.
    // For variable-input nodes (NoteController, MultiAdd), maxSignals is 0;
    // use gnNodeInputs() which returns the actual live count.
    if (maxSignals > 0)
        return maxSignals;
    // Only fall back to live input count for variable-input nodes.
    // Fixed-input nodes with 0 signal inputs (e.g. GMDLS whose only input is a mode)
    // must return 0 so their mode constant is not drawn as a connectable pin.
    if (nt == MULTIADD_ID || nt == NOTECONTROLLER_ID)
        return gi->Node->numInputs;
    return 0;
}

bool NodeCanvas::nodeHasEditButton(int guiIndex) const
{
    SynthController* sc = SynthController::instance();
    if (!sc) return false;

    int nodeType = sc->guiNode(guiIndex)->Node->id;

    // Variable-input nodes with nothing to configure
    if (nodeType == NOTECONTROLLER_ID || nodeType == MULTIADD_ID)
        return false;

    // VoiceManager always shows edit button (for arpeggiator editor)
    if (nodeType == VOICEMANAGER_ID)
        return true;

    // These nodes have custom editors that replace or supplement the generic panel
    if (nodeType == TRIGGERSEQ_ID || nodeType == SAPI_ID || nodeType == FORMULA_ID ||
        nodeType == SAMPLEREC_ID)
        return true;

    const NodeTypeDef* typeDef = NodeConfig::instance().getNodeType(nodeType);
    if (!typeDef) return false;

    // Has editable parameters (more inputs than required signals)
    bool hasParams = (typeDef->numMaxGUIInputs > typeDef->numReqGUIInputs);

    // Has mode groups or flags
    bool hasModes = false;
    for (const auto& input : typeDef->inputs)
    {
        if (input.isMode())
        {
            hasModes = true;
            break;
        }
    }

    // Constants/voice params always show edit button for value display
    if (nodeType >= CONSTANT_ID)
        return true;

    // OneShot Random has a Gain parameter but numMaxGUIInputs=0; treat like MIDISIGNAL
    if (nodeType == OSRAND_ID)
        return true;

    // Scale has a float parameter at inputs[numMaxGUIInputs] beyond the signal inputs
    if (nodeType == SCALE_ID)
        return true;

    return hasParams || hasModes;
}

std::string NodeCanvas::buildModeText(int guiIndex) const
{
    SynthController* sc = SynthController::instance();
    if (!sc) return "";

    int nodeType = sc->guiNode(guiIndex)->Node->id;
    int nodeID = guiIndex;
    const NodeTypeDef* typeDef = NodeConfig::instance().getNodeType(nodeType);
    if (!typeDef) return "";

    char buf[64];

    // Constants and OsRand: show L/R values of first parameter.
    // Constant stores its value in node->out (index -1); voice params store Scale at input[0].
    if ((nodeType == 35 || nodeType >= CONSTANT_ID) && nodeType != (int)SIGNAL_VISUALIZER_ID) // OsRand=35, constants>=64
    {
        DWORD valIdx = (nodeType == CONSTANT_ID) ? (DWORD)-1 : 0u;
        double l = sc->getInputValue((DWORD)nodeID, valIdx, 0);
        double r = sc->getInputValue((DWORD)nodeID, valIdx, 1);
        snprintf(buf, sizeof(buf), "%.2f / %.2f", l, r);
        return buf;
    }

    // SynthRoot, ChannelRoot, Shaper, Clip, CrossMix, OnePole, OneZero, Scaler
    if (nodeType < 2 || nodeType == 12 || nodeType == 14 || nodeType == 19 ||
        nodeType == 10 || nodeType == 11 || nodeType == 31)
    {
        double l = sc->getInputValue((DWORD)nodeID, 1, 0);
        double r = sc->getInputValue((DWORD)nodeID, 1, 1);
        snprintf(buf, sizeof(buf), "%.2f / %.2f", l, r);
        return buf;
    }

    // Mix
    if (nodeType == 20)
    {
        double l = sc->getInputValue((DWORD)nodeID, 2, 0);
        double r = sc->getInputValue((DWORD)nodeID, 2, 1);
        snprintf(buf, sizeof(buf), "%.2f / %.2f", l, r);
        return buf;
    }

    // Panning
    if (nodeType == 13)
    {
        double l = sc->getInputValue((DWORD)nodeID, 1, 0);
        snprintf(buf, sizeof(buf), "%.2f", l);
        return buf;
    }

    if (nodeType == SIGNAL_VISUALIZER_ID)
    {
        return "Configuration";
    }

    // General mode text from mode input
    int maxGUISignals = typeDef->numMaxGUIInputs;
    // MidiSignal needs +1
    if (nodeType == 29)
        maxGUISignals++;

    if (maxGUISignals < typeDef->numInputs && maxGUISignals < (int)typeDef->inputs.size())
    {
        const InputDef& modeDef = typeDef->inputs[maxGUISignals];
        int initialBits = sc->getInputMode((DWORD)nodeID, (DWORD)maxGUISignals);

        std::string mode;
        for (const auto& mg : modeDef.modeGroups)
        {
            if (mg.hideModeText)
                continue;
            int currentBits = (initialBits & (int)mg.mask) >> mg.shift;

            for (const auto& mi : mg.items)
            {
                if (currentBits == mi.value)
                {
                    if (!mode.empty()) mode += " ";
                    mode += mi.name;
                }
            }
        }

        if (mode.empty())
            mode = "Configuration";
        return mode;
    }

    return "Configuration";
}

ImVec2 NodeCanvas::nodeScreenPos(double nx, double ny, const ImVec2& canvasOrigin) const
{
    return ImVec2(canvasOrigin.x + ((float)nx + offsetX) * zoom,
                  canvasOrigin.y + ((float)ny + offsetY) * zoom);
}

ImVec2 NodeCanvas::outputPinPos(const ImVec2& nodePos) const
{
    return ImVec2(nodePos.x + (kNodeWidth - kPinInset) * zoom, nodePos.y + kOutputPinY * zoom);
}

ImVec2 NodeCanvas::inputPinPos(const ImVec2& nodePos, int pinIndex) const
{
    return ImVec2(nodePos.x + kPinInset * zoom, nodePos.y + (kFirstPinY + (float)pinIndex * kRowHeight) * zoom);
}

// ── Z-order management ───────────────────────────────────────────────────

void NodeCanvas::rebuildZOrder()
{
    SynthController* sc = SynthController::instance();
    if (!sc) return;
    int n = sc->numGUINodes();
    // Preserve existing order for surviving nodes, append any new ones at the back.
    std::vector<int> old = nodeZOrder;
    nodeZOrder.clear();
    std::unordered_set<int> seen;
    for (int nid : old)
    {
        if (sc->guiNode(nid))
        {
            nodeZOrder.push_back(nid);
            seen.insert(nid);
        }
    }
    for (DWORD nodeID : sc->activeNodeIDs())
    {
        if (!sc->guiNode(nodeID)->Visible) continue;
        int nid = (int)nodeID;
        if (!seen.count(nid))
            nodeZOrder.push_back(nid);
    }
}

void NodeCanvas::bringMultipleToFront(const std::unordered_set<int>& ids)
{
    // Single stable_partition pass: O(N) instead of O(S×N) individual bringToFront calls.
    std::stable_partition(nodeZOrder.begin(), nodeZOrder.end(),
                          [&](int nid) { return !ids.count(nid); });
    std::stable_partition(openEditPanels.begin(), openEditPanels.end(),
                          [&](int nid) { return !ids.count(nid); });
}

void NodeCanvas::bringToFront(int nodeID)
{
    auto it = std::find(nodeZOrder.begin(), nodeZOrder.end(), nodeID);
    if (it == nodeZOrder.end())
        nodeZOrder.push_back(nodeID);
    else if (std::next(it) != nodeZOrder.end())
    {
        nodeZOrder.erase(it);
        nodeZOrder.push_back(nodeID);
    }
    // Keep openEditPanels in sync so panel hit-testing matches visual z-order.
    auto pit = std::find(openEditPanels.begin(), openEditPanels.end(), nodeID);
    if (pit != openEditPanels.end() && std::next(pit) != openEditPanels.end())
    {
        openEditPanels.erase(pit);
        openEditPanels.push_back(nodeID);
    }
}

// ── Hit Testing ──────────────────────────────────────────────────────────

int NodeCanvas::hitTestNode(const ImVec2& mousePos, const ImVec2& canvasOrigin) const
{
    SynthController* sc = SynthController::instance();
    if (!sc) return -1;

    int hitID = -1;

    // Iterate in Z-order (back = frontmost); last match = topmost node.
    for (int nid : nodeZOrder)
    {
        auto* gi = sc->guiNode(nid);
        if (!gi || !gi->Visible) continue;
        double nx = gi->X;
        double ny = gi->Y;
        int numSignals = effectiveInputCount(nid);
        bool hasEditBtn = nodeHasEditButton(nid);
        int nodeTypeI = gi->Node->id;
        bool hasAddInput = (nodeTypeI == MULTIADD_ID || nodeTypeI == NOTECONTROLLER_ID);
        bool hasChannelBtnsI = (nodeTypeI == CHANNELROOT_ID);

        ImVec2 pos = nodeScreenPos(nx, ny, canvasOrigin);
        float w = kNodeWidth * zoom;
        float h = nodeHeight(numSignals, hasEditBtn, hasAddInput, hasChannelBtnsI) * zoom;

        if (mousePos.x >= pos.x && mousePos.x <= pos.x + w &&
            mousePos.y >= pos.y && mousePos.y <= pos.y + h)
        {
            hitID = nid;
        }
    }
    return hitID;
}

bool NodeCanvas::nodeOverlapsRect(int guiIndex, ImVec2 rectMin, ImVec2 rectMax,
                                  const ImVec2& canvasOrigin) const
{
    SynthController* sc = SynthController::instance();
    if (!sc) return false;

    double nx = sc->guiNode(guiIndex)->X;
    double ny = sc->guiNode(guiIndex)->Y;
    int numSignals = effectiveInputCount(guiIndex);
    bool hasEditBtn = nodeHasEditButton(guiIndex);
    int nodeTypeRI = sc->guiNode(guiIndex)->Node->id;
    bool hasAddInputRI = (nodeTypeRI == MULTIADD_ID || nodeTypeRI == NOTECONTROLLER_ID);
    bool hasChannelBtnsRI = (nodeTypeRI == CHANNELROOT_ID);

    ImVec2 pos = nodeScreenPos(nx, ny, canvasOrigin);
    float w = kNodeWidth * zoom;
    float h = nodeHeight(numSignals, hasEditBtn, hasAddInputRI, hasChannelBtnsRI) * zoom;

    // Normalize rect
    float rMinX = std::min(rectMin.x, rectMax.x);
    float rMinY = std::min(rectMin.y, rectMax.y);
    float rMaxX = std::max(rectMin.x, rectMax.x);
    float rMaxY = std::max(rectMin.y, rectMax.y);

    return pos.x < rMaxX && pos.x + w > rMinX &&
           pos.y < rMaxY && pos.y + h > rMinY;
}

void NodeCanvas::recursiveSelect(int nodeID, std::unordered_set<int>& visited)
{
    if (visited.count(nodeID))
        return;
    visited.insert(nodeID);
    selectedNodeIDs.insert(nodeID);

    SynthController* sc = SynthController::instance();
    if (!sc) return;

    if (!sc->guiNode(nodeID)) return;

    int numSignals = effectiveInputCount(nodeID);
    for (int pin = 0; pin < numSignals; pin++)
    {
        int srcID = sc->gnInput(nodeID, pin);
        if (isRealConnection(srcID, sc))
            recursiveSelect(srcID, visited);
    }
}

void NodeCanvas::syncSelectionToCore()
{
    SynthController* sc = SynthController::instance();
    if (!sc) return;

    // Diff-based: only update nodes whose selected state changed.
    // Avoids clearSelection() which iterates ALL internal nodes (including hidden
    // ModAdders/constants) through a cache-unfriendly std::map.
    for (int id : prevSyncedSelection)
        if (!selectedNodeIDs.count(id))
            sc->setSelected((DWORD)id, 0);
    for (int id : selectedNodeIDs)
        if (!prevSyncedSelection.count(id))
            sc->setSelected((DWORD)id, 1);
    prevSyncedSelection = selectedNodeIDs;
}

void NodeCanvas::deleteNodeMaybeSmart(int nodeID, bool singleNodeOnly)
{
    nodeZOrder.erase(std::remove(nodeZOrder.begin(), nodeZOrder.end(), nodeID), nodeZOrder.end());

    SynthController* sc = SynthController::instance();
    if (!sc) return;

    int gi = nodeID;
    if (gi < 0) return;

    int nodeType = sc->guiNode(gi)->Node->id;
    const NodeTypeDef* typeDef = NodeConfig::instance().getNodeType(nodeType);

    if (singleNodeOnly && typeDef && typeDef->allowSignalInsertion)
    {
        int input0ID = sc->gnInput(gi, 0);
        if (isRealConnection(input0ID, sc))
        {
            // Collect (toNodeID, pinIndex) where this node is the source
            std::vector<std::pair<int, int>> outputs;
            for (DWORD toNodeID : sc->activeNodeIDs())
            {
                if (!sc->guiNode(toNodeID)->Visible) continue;
                if ((int)toNodeID == nodeID) continue;
                int numSig = effectiveInputCount(toNodeID);
                for (int pin = 0; pin < numSig; pin++)
                {
                    if (sc->gnInput(toNodeID, pin) == nodeID)
                        outputs.push_back({(int)toNodeID, pin});
                }
            }
            sc->deleteNode((DWORD)nodeID);
            for (const auto& p : outputs)
                sc->connectInput((DWORD)input0ID, (DWORD)p.first, (DWORD)p.second);
            return;
        }
    }
    sc->deleteNode((DWORD)nodeID);
}

// ── Pin Hit Testing ─────────────────────────────────────────────────────

int NodeCanvas::hitTestOutputPin(const ImVec2& mousePos, const ImVec2& canvasOrigin) const
{
    SynthController* sc = SynthController::instance();
    if (!sc) return -1;

    float hitRadius = kPinRadius * zoom * 1.5f;
    int hitID = -1;

    for (int nid : nodeZOrder)
    {
        auto* gi = sc->guiNode(nid);
        if (!gi || !gi->Visible) continue;
        ImVec2 pos = nodeScreenPos(gi->X, gi->Y, canvasOrigin);
        ImVec2 pin = outputPinPos(pos);

        float dx = mousePos.x - pin.x;
        float dy = mousePos.y - pin.y;
        if (dx * dx + dy * dy <= hitRadius * hitRadius)
            hitID = nid;
    }
    return hitID;
}

NodeCanvas::PinHit NodeCanvas::hitTestInputPin(const ImVec2& mousePos, const ImVec2& canvasOrigin) const
{
    SynthController* sc = SynthController::instance();
    if (!sc) return {-1, -1};

    float hitRadius = kPinRadius * zoom * 1.5f;
    PinHit best = {-1, -1};

    for (int nid : nodeZOrder)
    {
        auto* gi = sc->guiNode(nid);
        if (!gi || !gi->Visible) continue;
        int numSignals = effectiveInputCount(nid);
        int nodeTypeHT = gi->Node->id;
        bool hasEditBtnHT = nodeHasEditButton(nid);
        ImVec2 pos = nodeScreenPos(gi->X, gi->Y, canvasOrigin);
        float w = kNodeWidth * zoom;

        for (int pin = 0; pin < numSignals; pin++)
        {
            ImVec2 pinPos = inputPinPos(pos, pin);
            float dx = mousePos.x - pinPos.x;
            float dy = mousePos.y - pinPos.y;
            if (dx * dx + dy * dy <= hitRadius * hitRadius)
                best = {nid, pin};
        }

        if ((nodeTypeHT == MULTIADD_ID || nodeTypeHT == NOTECONTROLLER_ID) && numSignals < 16)
        {
            float pillBaseY = pos.y + nodeHeight(numSignals, hasEditBtnHT, false) * zoom;
            float pillH     = kRowHeight * zoom;
            float pillInset = 8.f * zoom;
            ImVec2 pillMin(pos.x + pillInset, pillBaseY + 2.f * zoom);
            ImVec2 pillMax(pos.x + w - pillInset, pillBaseY + pillH - 2.f * zoom);
            if (mousePos.x >= pillMin.x && mousePos.x <= pillMax.x &&
                mousePos.y >= pillMin.y && mousePos.y <= pillMax.y)
                best = {nid, numSignals};
        }
    }
    return best;
}

// Point-to-segment squared distance (avoids sqrt)
static float distSqPointToSegment(const ImVec2& p, const ImVec2& a, const ImVec2& b)
{
    ImVec2 ab(b.x - a.x, b.y - a.y);
    ImVec2 ap(p.x - a.x, p.y - a.y);
    float t = (ab.x * ap.x + ab.y * ap.y) / (ab.x * ab.x + ab.y * ab.y + 1e-9f);
    t = (t < 0.f) ? 0.f : (t > 1.f) ? 1.f : t;
    float dx = a.x + t * ab.x - p.x;
    float dy = a.y + t * ab.y - p.y;
    return dx * dx + dy * dy;
}

NodeCanvas::WireHit NodeCanvas::hitTestWire(const ImVec2& mousePos, const ImVec2& canvasOrigin) const
{
    SynthController* sc = SynthController::instance();
    if (!sc) return {-1, -1, -1};

    int numNodes = sc->numGUINodes();
    float hitRadius = kWireThickness * zoom * 3.f;  // generous hit area
    float hitRadiusSq = hitRadius * hitRadius;

    for (DWORD toNodeID : sc->activeNodeIDs())
    {
        auto* toGi = sc->guiNode(toNodeID);
        if (!toGi || !toGi->Visible) continue;

        int numSignals = effectiveInputCount(toNodeID);
        double toNX = toGi->X;
        double toNY = toGi->Y;
        ImVec2 toPos = nodeScreenPos(toNX, toNY, canvasOrigin);

        for (int pin = 0; pin < numSignals; pin++)
        {
            int srcID = sc->gnInput(toNodeID, pin);
            if (!isRealConnection(srcID, sc)) continue;

            auto* fromGi = sc->guiNode(srcID);
            if (!fromGi || !fromGi->Visible) continue;

            double fromNX = fromGi->X;
            double fromNY = fromGi->Y;
            ImVec2 fromPos = nodeScreenPos(fromNX, fromNY, canvasOrigin);

            ImVec2 p0 = outputPinPos(fromPos);
            ImVec2 p3 = inputPinPos(toPos, pin);
            ImVec2 p1 = ImVec2(p0.x + kWireStubLen * zoom, p0.y);
            ImVec2 p2 = ImVec2(p3.x - kWireStubLen * zoom, p3.y);

            float d1 = distSqPointToSegment(mousePos, p0, p1);
            float d2 = distSqPointToSegment(mousePos, p1, p2);
            float d3 = distSqPointToSegment(mousePos, p2, p3);
            if (d1 <= hitRadiusSq || d2 <= hitRadiusSq || d3 <= hitRadiusSq)
                return {srcID, (int)toNodeID, pin};
        }
    }
    return {-1, -1, -1};
}

void NodeCanvas::drawGhostWire(ImDrawList* dl, const ImVec2& canvasOrigin)
{
    if (!isWireDragging || wireDragFromNodeID < 0)
        return;

    SynthController* sc = SynthController::instance();
    if (!sc) return;

    int gi = wireDragFromNodeID;
    if (gi < 0) return;

    ImVec2 fromPos = nodeScreenPos(sc->guiNode(gi)->X, sc->guiNode(gi)->Y, canvasOrigin);
    ImVec2 p0 = outputPinPos(fromPos);
    ImVec2 p3 = wireDragCurrentPos;
    ImVec2 p1 = ImVec2(p0.x + kWireStubLen * zoom, p0.y);
    ImVec2 p2 = ImVec2(p3.x - kWireStubLen * zoom, p3.y);

    ImU32 ghostColor = kColGhostWire;
    dl->AddLine(p0, p1, ghostColor, kWireThickness * zoom);
    dl->AddLine(p1, p2, ghostColor, kWireThickness * zoom);
    dl->AddLine(p2, p3, ghostColor, kWireThickness * zoom);
}

// ── Interaction ──────────────────────────────────────────────────────────

void NodeCanvas::handleNodeInteraction(const ImVec2& canvasPos, const ImVec2& canvasSize)
{
    // Block new canvas interactions when mouse is over an edit panel.
    // Exception: allow in-progress node drags, rubber-band selections, and wire drags
    // to keep tracking the mouse — otherwise movement over a panel causes stuck/jump behaviour.
    if (mouseOverEditPanel && !isDragging && !isRubberBanding && !isWireDragging && pressedNodeID == -1)
        return;

    SynthController* sc = SynthController::instance();
    if (!sc || !sc->isInitialized())
        return;

    ImGuiIO& io = ImGui::GetIO();
    ImVec2 mousePos = io.MousePos;

    auto openRename = [&](int nodeID) {
        renameNodeID = nodeID;
        renameText = sc->getName(nodeID);
        ImGui::OpenPopup("Rename node");
    };

    // ── Wire drag follows mouse every frame (click-to-start, click-to-finish) ──
    if (isWireDragging)
    {
        wireDragCurrentPos = mousePos;
    }

    // ── Left mouse press ──
    if (canvasHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    {
        // If already wire-dragging: click on input pin connects (stays in drag mode),
        // click on background cancels, click on node/output is ignored (stays in drag mode)
        if (isWireDragging)
        {
            PinHit target = hitTestInputPin(mousePos, canvasPos);
            if (target.nodeID != -1)
            {
                // Validate connection — self-connections (feedback) are allowed by the engine
                bool valid = true;
                int fromGI = wireDragFromNodeID;
                int toGI   = target.nodeID;

                if (sc->guiNode(fromGI) && sc->guiNode(toGI))
                {
                    bool fromGlobal = sc->guiNode(fromGI)->Node->isGlobal;
                    bool toGlobal   = sc->guiNode(toGI)->Node->isGlobal;
                    int  fromType   = sc->guiNode(fromGI)->Node->id;
                    int  toType     = sc->guiNode(toGI)->Node->id;

                    // Case 1: variable-input node at max capacity
                    if ((toType == NOTECONTROLLER_ID || toType == MULTIADD_ID) &&
                        sc->guiNode(toGI)->Node->numInputs >= 16)
                    {
                        showToast("No more than 16 inputs are allowed!");
                        valid = false;
                    }
                    // Case 2: voice node output → global node input
                    if (valid && !fromGlobal && toGlobal)
                    {
                        if (!(fromType == VOICEROOT_ID && toType == VOICEMANAGER_ID))
                        {
                            showToast("A voice node output cannot be connected to a global node input!");
                            valid = false;
                        }
                    }
                    // Case 3: VoiceRoot → VoiceManager but not at pin 0
                    if (valid && fromType == VOICEROOT_ID && toType == VOICEMANAGER_ID && target.pinIndex != 0)
                    {
                        showToast("Voice Root can only be attached to Voice Manager's Voice Root input!");
                        valid = false;
                    }
                    // Case 4: NoteController only accepts VoiceManager
                    if (valid && toType == NOTECONTROLLER_ID && fromType != VOICEMANAGER_ID)
                    {
                        showToast("Only Voice Manager can be input for Note Controller!");
                        valid = false;
                    }
                    // Case 4b: VoiceManager output only connects to NoteController
                    if (valid && fromType == VOICEMANAGER_ID && toType != NOTECONTROLLER_ID)
                    {
                        showToast("VoiceManager can only connect to NoteController!");
                        valid = false;
                    }
                    // Case 5: SampleRecorder → only SamplePlayer[0], WTFOsc[0], or EventSignal
                    if (valid && fromType == SAMPLEREC_ID)
                    {
                        bool ok = (toType == SAMPLER_ID    && target.pinIndex == 0) ||
                                  (toType == WTFOSC_ID     && target.pinIndex == 0) ||
                                  (toType == EVENTSIGNAL_ID);
                        if (!ok)
                        {
                            showToast("Sample Recorder can only be input for Sample Player or WTF Oscillator In input!");
                            valid = false;
                        }
                    }
                    // Case 6: TextToSpeech → only SamplePlayer[0] or WTFOsc[0]
                    if (valid && fromType == SAPI_ID)
                    {
                        bool ok = (toType == SAMPLER_ID  && target.pinIndex == 0) ||
                                  (toType == WTFOSC_ID   && target.pinIndex == 0);
                        if (!ok)
                        {
                            showToast("TextToSpeech can only be input for Sample Player or WTF Oscillator In input!");
                            valid = false;
                        }
                    }
                    // Case 7: GM.DLS → only SamplePlayer[0] or WTFOsc[0]
                    if (valid && fromType == GMDLS_ID)
                    {
                        bool ok = (toType == SAMPLER_ID  && target.pinIndex == 0) ||
                                  (toType == WTFOSC_ID   && target.pinIndex == 0);
                        if (!ok)
                        {
                            showToast("GM.DLS can only be input for Sample Player or WTF Oscillator In input!");
                            valid = false;
                        }
                    }
                    // Case 8: SamplePlayer In[0] only from SampleRecorder, SAPI, or GM.DLS
                    if (valid && toType == SAMPLER_ID && target.pinIndex == 0)
                    {
                        if (fromType != SAMPLEREC_ID && fromType != SAPI_ID && fromType != GMDLS_ID)
                        {
                            showToast("Sample Player's In can only be Sample Recorder, TextToSpeech or GM.DLS!");
                            valid = false;
                        }
                    }
                    // Case 9: WTFOsc In[0] only from SampleRecorder, SAPI, or GM.DLS
                    if (valid && toType == WTFOSC_ID && target.pinIndex == 0)
                    {
                        if (fromType != SAMPLEREC_ID && fromType != SAPI_ID && fromType != GMDLS_ID)
                        {
                            showToast("WTF Oscillator's In can only be Sample Recorder, TextToSpeech or GM.DLS!");
                            valid = false;
                        }
                    }
                    // Case 10: SyncOsc sync input[1] only from Oscillator or LFO
                    if (valid && toType == OSCSYNC_ID && target.pinIndex == 1)
                    {
                        if (fromType != OSCILLATOR_ID && fromType != LFO_ID)
                        {
                            showToast("Only Oscillator or LFO can be input for SyncOsc!");
                            valid = false;
                        }
                    }
                }

                if (valid)
                {
                    sc->killVoices();
                    sc->connectInput((DWORD)wireDragFromNodeID, (DWORD)target.nodeID, (DWORD)target.pinIndex);
                    sc->numGUINodes();
                    bringToFront(wireDragFromNodeID);
                    bringToFront(target.nodeID);
                }
                return; // stay in wire drag mode
            }

            // Click hit a node body or output pin — just consume the click, stay wiring
            int nodeHit = hitTestNode(mousePos, canvasPos);
            if (nodeHit != -1)
                return;

            // VoiceManager output can only connect to NoteController — no valid intermediate node exists.
            {
                int fromGI = wireDragFromNodeID;
                if (fromGI >= 0 && sc->guiNode(fromGI)->Node->id == (int)VOICEMANAGER_ID)
                {
                    showToast("VoiceManager can only connect to NoteController!");
                    isWireDragging = false;
                    wireDragFromNodeID = -1;
                    return;
                }
            }

            // Click on empty background — open menu to insert node and continue (continuous wire)
            // If user dismisses menu without selecting, wire drag ends (handled in popup close)
            wireDragInsertMode = true;
            wireDragInsertCanvasPos.x = (float)((mousePos.x - canvasPos.x) / zoom - offsetX);
            wireDragInsertCanvasPos.y = (float)((mousePos.y - canvasPos.y) / zoom - offsetY);
            contextMenuCanvasPos = wireDragInsertCanvasPos;
            showContextMenu = true;
            ImGui::OpenPopup("##nodeMenu");
            return;
        }

        // Node body hit is computed first — a foreground node body occludes pins of nodes behind it.
        int hitID = hitTestNode(mousePos, canvasPos);

        // Test pins BEFORE node body selection, but AFTER node occlusion check.
        // Shift+click on output pin = recursive select; only start wire drag when shift not held.
        bool shiftHeld = isShiftHeld();
        int outputHit = hitTestOutputPin(mousePos, canvasPos);
        if (outputHit != -1 && !shiftHeld)
        {
            // Start wire drag from output pin (click-to-start)
            isWireDragging = true;
            wireDragFromNodeID = outputHit;
            wireDragCurrentPos = mousePos;
            pressedNodeID = -1;
            bringToFront(outputHit);
            return;
        }

        PinHit inputHit = hitTestInputPin(mousePos, canvasPos);
        // Only disconnect if no node body is occluding this pin from a different node.
        if (inputHit.nodeID != -1 && (hitID == -1 || hitID == inputHit.nodeID))
        {
            // Check if this input is already wired — disconnect it.
            // Guard: skip the "Add Input" pill (pinIndex == numInputs for variable-input nodes).
            int gi = inputHit.nodeID;
            if (gi >= 0)
            {
                int nodeTypeHit = sc->guiNode(gi)->Node->id;
                bool isAddInputPill =
                    (nodeTypeHit == MULTIADD_ID || nodeTypeHit == NOTECONTROLLER_ID) &&
                    (inputHit.pinIndex >= sc->guiNode(gi)->Node->numInputs);
                if (!isAddInputPill)
                {
                    int srcID = sc->gnInput(gi, inputHit.pinIndex);
                    if (isRealConnection(srcID, sc))
                    {
                        sc->killVoices();
                        bringToFront(inputHit.nodeID);
                        sc->disconnectInput((DWORD)inputHit.nodeID, (DWORD)inputHit.pinIndex);
                        sc->numGUINodes(); // refresh accessor
                        return;
                    }
                }
            }
        }
        double now = ImGui::GetTime();

        // Double-click detection
        bool isDoubleClick = false;
        if (hitID != -1 && hitID == lastClickNodeID &&
            (now - lastClickTime) < kDoubleClickTime)
        {
            isDoubleClick = true;
            lastClickNodeID = -1;
            lastClickTime = 0.0;
        }
        else
        {
            lastClickNodeID = hitID;
            lastClickTime = now;
        }

        if (hitID != -1)
        {
            bringToFront(hitID);
            if (isDoubleClick)
            {
                auto* info = sc->guiNode(hitID);
                int nodeType = info->Node->id;

                if (nodeType == CHANNELROOT_ID || nodeType == VOICEMANAGER_ID)
                {
                    // Toggle mute
                    if (mutedNodeIDs.count(hitID))
                    {
                        mutedNodeIDs.erase(hitID);
                        sc->setNodeProcessingFlags((DWORD)hitID, NODE_PROCESSING_DEFAULT);
                    }
                    else
                    {
                        mutedNodeIDs.insert(hitID);
                        sc->setNodeProcessingFlags((DWORD)hitID, NODE_PROCESSING_MUTE);
                    }
                }
                else if (mousePos.y < nodeScreenPos(info->X, info->Y, canvasPos).y + kHeaderHeight * zoom)
                {
                    openRename(hitID);
                }
            }
            else
            {
                // Single click on node
                // Skip selection/drag if click lands on channel buttons (Load/Save Channel)
                int gi = hitID;
                int nodeType = (gi >= 0) ? sc->guiNode(gi)->Node->id : -1;
                bool clickedChannelBtn = false;
                if (nodeType == CHANNELROOT_ID && gi >= 0)
                {
                    int numSig = effectiveInputCount(gi);
                    bool hasEdit = nodeHasEditButton(gi);
                    ImVec2 nodePos = nodeScreenPos(sc->guiNode(gi)->X, sc->guiNode(gi)->Y, canvasPos);
                    float btnBaseY = nodePos.y + (kHeaderHeight + (float)numSig * kRowHeight
                                                  + (hasEdit ? kEditButtonHeight : 0.f)) * zoom;
                    float btnTotalH = kEditButtonHeight * zoom * 2.f;
                    clickedChannelBtn = (mousePos.y >= btnBaseY && mousePos.y <= btnBaseY + btnTotalH);
                }

                if (!clickedChannelBtn)
                {
                    bool ctrl = isCtrlHeld();
                    // shiftHeld already computed above for output-pin check

                    if (shiftHeld)
                    {
                        // Shift+click: recursive upstream select
                        if (!ctrl)
                            selectedNodeIDs.clear();
                        {
                            std::unordered_set<int> visited;
                            recursiveSelect(hitID, visited);
                        }
                        bringMultipleToFront(selectedNodeIDs);
                    }
                    else if (ctrl)
                    {
                        // Ctrl+click: toggle
                        if (selectedNodeIDs.count(hitID))
                            selectedNodeIDs.erase(hitID);
                        else
                            selectedNodeIDs.insert(hitID);
                    }
                    else
                    {
                        // Plain click
                        if (!selectedNodeIDs.count(hitID))
                        {
                            selectedNodeIDs.clear();
                            selectedNodeIDs.insert(hitID);
                        }
                        // If already selected, keep selection (for group drag)
                    }

                    syncSelectionToCore();

                    // Prepare for potential drag
                    pressedNodeID = hitID;
                    dragStartMouse = mousePos;
                    dragStartOffsetX = offsetX;
                    dragStartOffsetY = offsetY;
                    dragStartNodePos.clear();
                    dragStartNodePos.reserve(selectedNodeIDs.size());
                    for (int id : selectedNodeIDs)
                    {
                        if (!sc->guiNode(id)) continue;
                        dragStartNodePos[id] = ImVec2((float)sc->guiNode(id)->X, (float)sc->guiNode(id)->Y);
                    }
                    isDragging = false;
                }
            }
        }
        else
        {
            // Click on empty canvas
            if (!isCtrlHeld())
            {
                selectedNodeIDs.clear();
                syncSelectionToCore();
            }

            // Start rubber-band
            isRubberBanding = true;
            rubberBandStart = mousePos;
            rubberBandCurrent = mousePos;
            pressedNodeID = -1;
            dragStartNodePos.clear();
        }
    }

    // ── Left mouse held: node drag or rubber-banding ──
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left) && !isWireDragging)
    {
        if (pressedNodeID != -1)
        {
            // Node drag
            float dx = mousePos.x - dragStartMouse.x;
            float dy = mousePos.y - dragStartMouse.y;

            if (!isDragging)
            {
                // Check drag threshold
                if (std::abs(dx) > kDragThreshold || std::abs(dy) > kDragThreshold)
                    isDragging = true;
            }

            if (isDragging)
            {
                // Auto-scroll when dragging close to canvas borders.
                // Keep dragged nodes under the cursor while panning by applying
                // the inverse world delta to the dragged selection.
                ImVec2 mouseLocal(mousePos.x - canvasPos.x, mousePos.y - canvasPos.y);
                const float edgeZonePx = 64.f;
                const float maxScrollPxPerSec = 900.f;

                auto edgeFactor = [edgeZonePx](float distToEdge) -> float
                {
                    float clamped = std::max(0.f, std::min(distToEdge, edgeZonePx));
                    return (edgeZonePx - clamped) / edgeZonePx;
                };

                float leftDist   = mouseLocal.x;
                float rightDist  = canvasSize.x - mouseLocal.x;
                float topDist    = mouseLocal.y;
                float bottomDist = canvasSize.y - mouseLocal.y;

                float scrollX = 0.f;
                float scrollY = 0.f;

                if (leftDist < edgeZonePx)
                    scrollX += edgeFactor(leftDist) * maxScrollPxPerSec * io.DeltaTime;
                if (rightDist < edgeZonePx)
                    scrollX -= edgeFactor(rightDist) * maxScrollPxPerSec * io.DeltaTime;
                if (topDist < edgeZonePx)
                    scrollY += edgeFactor(topDist) * maxScrollPxPerSec * io.DeltaTime;
                if (bottomDist < edgeZonePx)
                    scrollY -= edgeFactor(bottomDist) * maxScrollPxPerSec * io.DeltaTime;

                if (scrollX != 0.f || scrollY != 0.f)
                {
                    float panWorldX = scrollX / zoom;
                    float panWorldY = scrollY / zoom;

                    offsetX += panWorldX;
                    offsetY += panWorldY;
                }

                if (!dragStartNodePos.empty())
                {
                    float totalDxNode = (mousePos.x - dragStartMouse.x) / zoom;
                    float totalDyNode = (mousePos.y - dragStartMouse.y) / zoom;
                    float panCompX = dragStartOffsetX - offsetX;
                    float panCompY = dragStartOffsetY - offsetY;

                    float appliedDx = totalDxNode + panCompX;
                    float appliedDy = totalDyNode + panCompY;

                    if (snapToGrid)
                    {
                        auto anchorIt = dragStartNodePos.find(pressedNodeID);
                        if (anchorIt != dragStartNodePos.end())
                        {
                            float anchorTargetX = anchorIt->second.x + appliedDx;
                            float anchorTargetY = anchorIt->second.y + appliedDy;
                            float snappedAnchorX = snapWorldToGrid(anchorTargetX);
                            float snappedAnchorY = snapWorldToGrid(anchorTargetY);
                            appliedDx = snappedAnchorX - anchorIt->second.x;
                            appliedDy = snappedAnchorY - anchorIt->second.y;
                        }
                    }

                    for (int id : selectedNodeIDs)
                    {
                        auto sit = dragStartNodePos.find(id);
                        if (sit == dragStartNodePos.end()) continue;
                        float targetX = sit->second.x + appliedDx;
                        float targetY = sit->second.y + appliedDy;
                        sc->setX((DWORD)id, targetX);
                        sc->setY((DWORD)id, targetY);
                    }
                }

                // Must re-query numGUINodes to refresh accessor after position changes
                sc->numGUINodes();
            }
        }
        else if (isRubberBanding)
        {
            rubberBandCurrent = mousePos;

            // Update selection based on rubber-band rect
            bool ctrl = io.KeyCtrl;
            if (!ctrl)
                selectedNodeIDs.clear();

            for (DWORD nodeID : sc->activeNodeIDs())
            {
                if (nodeOverlapsRect(nodeID, rubberBandStart, rubberBandCurrent, canvasPos))
                {
                    selectedNodeIDs.insert((int)nodeID);
                }
            }
            // Single O(N) pass to bring all selected nodes to front.
            bringMultipleToFront(selectedNodeIDs);
            syncSelectionToCore();
        }
    }

    // ── Left mouse release ──
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
    {
        isDragging = false;
        pressedNodeID = -1;
        isRubberBanding = false;
        dragStartNodePos.clear();
    }

    // ── Right-button release: open context menu if no panning occurred ──
    // (Right-drag pans; wire drag state is preserved during pan, same as zoom)
    if (canvasHovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
        !isDragging && !isWireDragging && !didPan)
    {
        WireHit wireHit = hitTestWire(mousePos, canvasPos);
        if (wireHit.fromID >= 0 && wireHit.toID >= 0)
        {
            // Right-release on wire → open menu for "insert node in middle"
            contextWireFromID = wireHit.fromID;
            contextWireToID = wireHit.toID;
            contextWirePinIndex = wireHit.pinIndex;
            // Position new node at the right-click position (upper-left corner at cursor)
            int fromGI = wireHit.fromID;
            int toGI = wireHit.toID;
            if (fromGI >= 0 && toGI >= 0)
            {
                contextMenuCanvasPos.x = (float)((mousePos.x - canvasPos.x) / zoom - offsetX);
                contextMenuCanvasPos.y = (float)((mousePos.y - canvasPos.y) / zoom - offsetY);
            }
            else
            {
                contextMenuCanvasPos = ImVec2(
                    (mousePos.x - canvasPos.x) / zoom - offsetX,
                    (mousePos.y - canvasPos.y) / zoom - offsetY
                );
            }
            showContextMenu = true;
            ImGui::OpenPopup("##nodeMenu");
        }
        else
        {
            int hitID = hitTestNode(mousePos, canvasPos);
            if (hitID != -1)
            {
                openRename(hitID);
            }
            else
            {
                // Right-release on empty canvas → open node creation menu.
                // Capture current selection into clipboard for Linux-style paste.
                buildClipboardFromSelection();
                contextWireFromID = -1;
                contextWireToID = -1;
                contextWirePinIndex = -1;
                contextMenuCanvasPos = ImVec2(
                    (mousePos.x - canvasPos.x) / zoom - offsetX,
                    (mousePos.y - canvasPos.y) / zoom - offsetY
                );
                showContextMenu = true;
                ImGui::OpenPopup("##nodeMenu");
            }
        }
    }

    // ── Delete key ──
    if (canvasHovered && ImGui::IsKeyPressed(ImGuiKey_Delete))
    {
        sc->killVoices();
        std::vector<int> toDelete(selectedNodeIDs.begin(), selectedNodeIDs.end());
        for (int id : toDelete)
        {
            int gi = id;
            int type = (gi >= 0) ? sc->guiNode(gi)->Node->id : -1;
            // Protect structural nodes (SynthRoot/ChannelRoot/NoteController/VoiceManager)
            if (type >= 0 && type <= (int)VOICEMANAGER_ID)
                continue;
            deleteNodeMaybeSmart(id, (int)toDelete.size() == 1);
        }
        selectedNodeIDs.clear();
        syncSelectionToCore();
        sc->numGUINodes(); // refresh accessor
    }
}

// ── Copy / Paste (Linux-style: selection is clipboard) ───────────────────────

// Never include these structural node types in the clipboard.
static bool isStructuralNodeType(int type)
{
    return type == (int)SYNTHROOT_ID ||
           type == (int)CHANNELROOT_ID ||
           type == (int)NOTECONTROLLER_ID;
}

// Returns true for node types that can never be global
// (VoiceRoot and all voice-parameter nodes with typeID > CONSTANT_ID).
static bool isVoiceOnlyNodeType(int type)
{
    return type == (int)VOICEROOT_ID || (type > (int)CONSTANT_ID && type != (int)SIGNAL_VISUALIZER_ID);
}

void NodeCanvas::buildClipboardFromSelection()
{
    clipboard.clear();
    if (selectedNodeIDs.empty())
        return;

    SynthController* sc = SynthController::instance();
    if (!sc)
        return;

    // Filter: skip structural nodes
    std::vector<int> selIDs;
    for (int id : selectedNodeIDs)
    {
        int gi = id;
        if (gi < 0)
            continue;
        if (isStructuralNodeType(sc->guiNode(gi)->Node->id))
            continue;
        selIDs.push_back(id);
    }
    if (selIDs.empty())
        return;

    // Compute centroid of filtered set
    double cx = 0, cy = 0;
    for (int id : selIDs)
    {
        int gi = id;
        if (gi >= 0) { cx += sc->guiNode(gi)->X; cy += sc->guiNode(gi)->Y; }
    }
    cx /= (double)selIDs.size();
    cy /= (double)selIDs.size();

    // Build ID → clipboard-index map
    std::unordered_map<int, int> idToClipIdx;
    for (int idx = 0; idx < (int)selIDs.size(); idx++)
        idToClipIdx[selIDs[idx]] = idx;

    for (int id : selIDs)
    {
        int gi = id;
        if (gi < 0)
            continue;

        ClipboardNode cn;
        cn.typeID   = sc->guiNode(gi)->Node->id;
        cn.channel  = sc->guiNode(gi)->FixedChannel;
        cn.isGlobal = sc->guiNode(gi)->Node->isGlobal;
        cn.relX     = sc->guiNode(gi)->X - cx;
        cn.relY     = sc->guiNode(gi)->Y - cy;

        int numSignals = effectiveInputCount(gi);
        cn.inputs.resize(numSignals);
        cn.internalWires.resize(numSignals, -1);

        for (int p = 0; p < numSignals; p++)
        {
            cn.inputs[p].valL = sc->getInputValue(gi, p, 0);
            cn.inputs[p].valR = sc->getInputValue(gi, p, 1);
            cn.inputs[p].mode = sc->getInputMode(gi, p);

            int srcID = sc->gnInput(gi, p);
            if (isRealConnection(srcID, sc))
            {
                auto it = idToClipIdx.find(srcID);
                if (it != idToClipIdx.end())
                    cn.internalWires[p] = it->second;
            }
        }

        clipboard.push_back(std::move(cn));
    }
}

void NodeCanvas::pasteNodes(bool forceGlobal, bool forceVoice)
{
    if (clipboard.empty())
        return;

    SynthController* sc = SynthController::instance();
    if (!sc)
        return;

    // Build a filtered list of clipboard indices eligible to paste:
    //   "Paste as Global": skip VoiceRoot and voice-only parameter nodes (cannot be global)
    //   "Paste as Voice":  skip VoiceManager (cannot be a voice node)
    std::vector<int> validIndices;
    for (int i = 0; i < (int)clipboard.size(); i++)
    {
        const auto& cn = clipboard[i];
        if (forceGlobal && isVoiceOnlyNodeType(cn.typeID))
            continue;
        if (forceVoice && cn.typeID == (int)VOICEMANAGER_ID)
            continue;
        validIndices.push_back(i);
    }
    if (validIndices.empty())
        return;

    std::unordered_set<int> validSet(validIndices.begin(), validIndices.end());
    ImVec2 pasteAnchor = snapToGrid ? snapWorldPosToGrid(contextMenuCanvasPos) : contextMenuCanvasPos;

    sc->killVoices();

    // Create new nodes; map clipboard index → new node ID
    std::unordered_map<int, int> clipToNewID;
    for (int i : validIndices)
    {
        const auto& cn = clipboard[i];
        double px = pasteAnchor.x + cn.relX;
        double py = pasteAnchor.y + cn.relY;

        bool isGlobal = cn.isGlobal;
        if (forceGlobal) isGlobal = true;
        if (forceVoice)  isGlobal = false;
        // Voice-parameter types can never be global regardless of override
        if (isVoiceOnlyNodeType(cn.typeID)) isGlobal = false;

        SynthNode* newNode = sc->createGUINode((DWORD)cn.typeID, (DWORD)cn.channel,
                                               (DWORD)(isGlobal ? 1 : 0), px, py);
        clipToNewID[i] = newNode ? (int)newNode->valueOffset : -1;
    }

    // Restore parameter values and modes
    for (int i : validIndices)
    {
        auto it = clipToNewID.find(i);
        if (it == clipToNewID.end() || it->second < 0)
            continue;
        const auto& cn = clipboard[i];
        int newID = it->second;
        int numParams = std::min((int)cn.inputs.size(), 16);
        for (int p = 0; p < numParams; p++)
        {
            sc->setInputValue((DWORD)newID, (DWORD)p, cn.inputs[p].valL, cn.inputs[p].valR);
            if (cn.inputs[p].mode != 0)
                sc->setInputMode((DWORD)newID, (DWORD)p, (DWORD)cn.inputs[p].mode);
        }
    }

    // Reconnect internal wires (only between nodes that survived the filter)
    for (int i : validIndices)
    {
        auto it = clipToNewID.find(i);
        if (it == clipToNewID.end() || it->second < 0)
            continue;
        const auto& cn = clipboard[i];
        int newToID = it->second;
        for (int p = 0; p < (int)cn.internalWires.size(); p++)
        {
            int srcClipIdx = cn.internalWires[p];
            if (srcClipIdx < 0 || !validSet.count(srcClipIdx))
                continue;
            auto srcIt = clipToNewID.find(srcClipIdx);
            if (srcIt == clipToNewID.end() || srcIt->second < 0)
                continue;
            sc->connectInput((DWORD)srcIt->second, (DWORD)newToID, (DWORD)p);
        }
    }

    // Clear old selection; select and bring all pasted nodes to front
    selectedNodeIDs.clear();
    for (auto& [clipIdx, newID] : clipToNewID)
    {
        if (newID >= 0)
        {
            selectedNodeIDs.insert(newID);
            bringToFront(newID);
        }
    }
    syncSelectionToCore();
    sc->numGUINodes(); // refresh accessor
}

// ── Edit Panel helpers ────────────────────────────────────────────────────────

// Compute the pixel size of an edit panel (before zoom) for a given node.
// Called by updateMouseOverEditPanel, drawEditPanel pre-pass, and drawEditPanel main loop.
NodeCanvas::EditPanelSize NodeCanvas::calcEditPanelSize(int nodeID, int nodeType,
                                                         const NodeTypeDef* typeDef) const
{
    SynthController* sc = SynthController::instance();

    float pw = kEditPanelWidth;

    int modeInputIdx = typeDef->numMaxGUIInputs;
    if (!(modeInputIdx < typeDef->numInputs && modeInputIdx < (int)typeDef->inputs.size()))
        modeInputIdx = -1;
    if (nodeType == MIDISIGNAL_ID)
        modeInputIdx = 1;

    int numParams = 0;
    for (int i = typeDef->numReqGUIInputs; i < typeDef->numMaxGUIInputs && i < (int)typeDef->inputs.size(); i++)
        numParams++;
    if (nodeType == CONSTANT_ID || nodeType == MIDISIGNAL_ID || nodeType == OSRAND_ID || nodeType == SCALE_ID || (nodeType > CONSTANT_ID && nodeType != (int)SIGNAL_VISUALIZER_ID))
        numParams = 1;

    float flagsH = 0.f;
    if (modeInputIdx >= 0 && modeInputIdx < (int)typeDef->inputs.size())
    {
        const InputDef& modeDef = typeDef->inputs[modeInputIdx];
        int numGenericGroups = 0;
        for (const auto& mg : modeDef.modeGroups)
            if (mg.showFor < 0) numGenericGroups++;
        if (numGenericGroups > 0 || !modeDef.modeFlags.empty())
        {
            flagsH = kEditLabelH + kEditFlagH;
            flagsH += (float)numGenericGroups * kEditFlagH;
        }
    }

    float ph = kEditHeaderH + (float)numParams * kEditKnobDiam + flagsH + 4.f;

    if (nodeType == VOICEMANAGER_ID)
    {
        pw = std::max(pw, ArpEditor::kTotalW + 8.f);
        ph += 4.f + ArpEditor::kTotalH + 4.f;
    }
    if (nodeType == TRIGGERSEQ_ID && sc)
    {
        int tsMode  = sc->getInputMode((DWORD)nodeID, TRIGGERSEQ_MODE);
        int tsCount = tsMode & (int)TRIGGERSEQ_COUNTMASK;
        if (tsCount < 1 || tsCount > 16) tsCount = 16;
        ph += 4.f + 20.f + 20.f + 12.f + tsCount * 14.f + 4.f;
    }
    if (nodeType == SAPI_ID || nodeType == FORMULA_ID)
        ph += 4.f + 72.f + 4.f + 20.f + 8.f;
    if (nodeType == SAMPLEREC_ID)
        ph += kEditKnobDiam;
    if (nodeType == (int)SIGNAL_VISUALIZER_ID)
    {
        // Override ph entirely: avoid the over-allocated kEditFlagH for the (absent) inline
        // checkbox row and the spurious +4 base padding — the viz section supplies its own.
        // Actual drawing: header(25) + flags-label(16) + mode-combo(18) + [viz section]
        int svMode = sc ? sc->getInputMode((DWORD)nodeID, (DWORD)SIGNAL_VISUALIZER_MODE) : 0;
        int svDisp = svMode & SIGNAL_VISUALIZER_DISPLAYMASK;
        ph = kEditHeaderH + kEditLabelH + kEditFlagH; // 25 + 16 + 18 = 59
        if (svDisp == (int)SIGNAL_VISUALIZER_RAW_TIMELINE)
            ph += 4.f + 120.f + 4.f + 14.f + 4.f + 18.f + 4.f;
        else if (svDisp == (int)SIGNAL_VISUALIZER_SPECTRUM_TIMELINE)
            ph += 4.f + 120.f + 4.f + 4.f * (18.f + 4.f);
        else if (svDisp == (int)SIGNAL_VISUALIZER_SPECTRUM)
            ph += 4.f + 120.f + 4.f + 4.f * (18.f + 4.f);
        else
            ph += 4.f + 120.f + 4.f;
    }

    return { pw, ph };
}

// Remove an edit panel and clean up all associated per-panel state.
void NodeCanvas::closeEditPanel(int nodeID)
{
    openEditPanels.erase(std::find(openEditPanels.begin(), openEditPanels.end(), nodeID));
    for (auto it = paramSyncState.begin(); it != paramSyncState.end(); )
        it = ((uint32_t)(it->first >> 32) == (uint32_t)nodeID) ? paramSyncState.erase(it) : std::next(it);
    textEditBuffers.erase(nodeID);
}

// Draw a checkbox (bg + border + optional checkmark) at the given screen position.
void NodeCanvas::drawCheckbox(ImDrawList* dl, ImVec2 min, float sz, bool checked, float z) const
{
    ImVec2 max(min.x + sz, min.y + sz);
    dl->AddRectFilled(min, max, kColCheckboxBg);
    dl->AddRect(min, max, kColCheckboxRim, 0.f, 0, 1.f);
    if (checked)
    {
        dl->AddLine(ImVec2(min.x + 2*z, min.y + sz*0.5f),
                    ImVec2(min.x + sz*0.4f, max.y - 2*z), kColCheckmark, 1.5f);
        dl->AddLine(ImVec2(min.x + sz*0.4f, max.y - 2*z),
                    ImVec2(max.x - 2*z, min.y + 2*z), kColCheckmark, 1.5f);
    }
}

void NodeCanvas::updateMouseOverEditPanel(const ImVec2& canvasOrigin)
{
    mouseOverEditPanel = false;
    if (openEditPanels.empty())
        return;

    if (knobDragNodeID >= 0)
    {
        mouseOverEditPanel = true;
        return;
    }

    SynthController* sc = SynthController::instance();
    if (!sc || !sc->isInitialized())
        return;

    ImVec2 mousePos = ImGui::GetIO().MousePos;

    for (int j = (int)openEditPanels.size() - 1; j >= 0; --j)
    {
        int nodeID = openEditPanels[j];
        int gi = nodeID;
        if (gi < 0) continue;
        auto* giInfo = sc->guiNode(gi);
        if (!giInfo) continue;

        int nodeType = giInfo->Node->id;
        const NodeTypeDef* typeDef = NodeConfig::instance().getNodeType(nodeType);
        if (!typeDef) continue;

        ImVec2 nodePos = nodeScreenPos(giInfo->X, giInfo->Y, canvasOrigin);
        float px = nodePos.x + kNodeWidth * zoom;
        float py = nodePos.y;

        EditPanelSize eps = calcEditPanelSize(nodeID, nodeType, typeDef);
        float pw = eps.pw * zoom;
        float ph = eps.ph * zoom;

        if (mousePos.x >= px && mousePos.x <= px + pw &&
            mousePos.y >= py && mousePos.y <= py + ph)
        {
            mouseOverEditPanel = true;
            return;
        }
    }
}

void NodeCanvas::drawEditPanel(ImDrawList* dl, const ImVec2& canvasOrigin)
{
    if (openEditPanels.empty())
        return;

    SynthController* sc = SynthController::instance();
    if (!sc || !sc->isInitialized())
    {
        openEditPanels.clear();
        return;
    }

    ImGuiIO& io = ImGui::GetIO();
    ImVec2 mousePos = io.MousePos;

    const bool ctrlHeld = isCtrlHeld();

    // Release knob drag when mouse released
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        knobDragNodeID = -1;
        knobDragParam = -1;
    }

    // Snapshot copy so the loop body can safely erase from openEditPanels.
    // Order is preserved: index 0 = bottommost panel, back = topmost (last drawn).
    std::vector<int> panelIDs = openEditPanels;

    // Pre-pass: find the topmost panel (highest index) whose bounding rect contains
    // the mouse.  Only that panel will respond to click events this frame.
    int topmostUnderMouse = -1;
    {
        ImVec2 mpos = ImGui::GetIO().MousePos;
        for (int j = (int)panelIDs.size() - 1; j >= 0; --j)
        {
            int pid = panelIDs[j];
            int pgi = pid;
            if (pgi < 0) continue;
            auto* pgiInfo = sc->guiNode(pgi);
            if (!pgiInfo) continue;
            int ptype = pgiInfo->Node->id;
            const NodeTypeDef* pdef = NodeConfig::instance().getNodeType(ptype);
            if (!pdef) continue;

            ImVec2 np2 = nodeScreenPos(pgiInfo->X, pgiInfo->Y, canvasOrigin);
            float ppx = np2.x + kNodeWidth * zoom;
            float ppy = np2.y;
            EditPanelSize eps = calcEditPanelSize(pid, ptype, pdef);
            float ppw = eps.pw * zoom;
            float pph = eps.ph * zoom;

            if (mpos.x >= ppx && mpos.x <= ppx + ppw && mpos.y >= ppy && mpos.y <= ppy + pph)
            {
                topmostUnderMouse = pid;
                break;
            }
        }
    }

    // While any ImGui popup is open, suppress all custom click handling.
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
        topmostUnderMouse = -1;

    // Bring the interacted panel's node to front on click.
    if (topmostUnderMouse != -1 && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        bringToFront(topmostUnderMouse);

    for (int nodeID : panelIDs)
    {
        int gi = nodeID;
        if (gi < 0)
        {
            closeEditPanel(nodeID);
            continue;
        }
        auto* giInfo = sc->guiNode(gi);
        if (!giInfo)
        {
            closeEditPanel(nodeID);
            continue;
        }

        int nodeType = giInfo->Node->id;
        const NodeTypeDef* typeDef = NodeConfig::instance().getNodeType(nodeType);
        if (!typeDef)
        {
            closeEditPanel(nodeID);
            continue;
        }

        double nx = giInfo->X;
        double ny = giInfo->Y;
        ImVec2 nodePos = nodeScreenPos(nx, ny, canvasOrigin);
        float nodeW = kNodeWidth * zoom;
        float z = zoom; // shorthand

        // Panel origin: right edge of node, top-aligned
        float px = nodePos.x + nodeW;
        float py = nodePos.y;
        float pw = kEditPanelWidth * z;
        float fontSize = 12.f * z;
        float headerFontSize = 15.f * z;

        // Resolve mode input index and current mode
        int modeInputIdx = typeDef->numMaxGUIInputs;
        if (!(modeInputIdx < typeDef->numInputs && modeInputIdx < (int)typeDef->inputs.size()))
            modeInputIdx = -1;
        // Midi CC: Mode is at inputs[1]; numMaxGUIInputs=0 would wrongly point at Scale (inputs[0]).
        if (nodeType == MIDISIGNAL_ID)
            modeInputIdx = 1;
        int currentMode = (modeInputIdx >= 0) ? sc->getInputMode((DWORD)nodeID, (DWORD)modeInputIdx) : 0;

        int paramStart = typeDef->numReqGUIInputs;
        int paramEnd = typeDef->numMaxGUIInputs;
        int numParams = 0;
        for (int i = paramStart; i < paramEnd && i < (int)typeDef->inputs.size(); i++)
            numParams++;

        // Constant nodes store their value in node->out (no config inputs); inject one synthetic row.
        bool isConstant = (nodeType == CONSTANT_ID);
        if (isConstant) numParams = 1;
        // Voice param and Midi CC nodes have a Scale input at inputs[0] but numMaxGUIInputs=0,
        // so the regular loop skips it; inject one row to show the Scale knob.
        bool isVoiceInput = (nodeType == MIDISIGNAL_ID || nodeType == OSRAND_ID || (nodeType > CONSTANT_ID && nodeType != (int)SIGNAL_VISUALIZER_ID));
        if (isVoiceInput) numParams = 1;
        // Scale node: float parameter is at inputs[numMaxGUIInputs], beyond the signal input range.
        if (nodeType == SCALE_ID) { paramStart = typeDef->numMaxGUIInputs; paramEnd = typeDef->numInputs; numParams = 1; }
        // Constant and voice params use -1..1 signal range; Midi CC keeps its -128..128 config range.
        bool isSignalRange = (isConstant || (nodeType > CONSTANT_ID && nodeType != (int)SIGNAL_VISUALIZER_ID));
        InputDef signalRangeDef;  // used for Constant and voice params
        if (isSignalRange)
        {
            signalRangeDef.name           = isConstant ? "Value" : typeDef->inputs[0].name;
            signalRangeDef.range          = 1;
            signalRangeDef.minVal         = -1.0;
            signalRangeDef.maxVal         =  1.0;
            signalRangeDef.displayMapping = 0;
            signalRangeDef.singleInput    = false;
        }

        // Panel size from shared helper
        EditPanelSize eps = calcEditPanelSize(nodeID, nodeType, typeDef);
        pw = eps.pw * z;
        float ph = eps.ph * z;

        bool isVoiceManager = (nodeType == VOICEMANAGER_ID);

        // Count visible flags (for layout)
        float flagsH = 0.f;
        int numFlags = 0;
        if (modeInputIdx >= 0 && modeInputIdx < (int)typeDef->inputs.size())
        {
            const InputDef& modeDef = typeDef->inputs[modeInputIdx];
            if (!modeDef.modeGroups.empty() || !modeDef.modeFlags.empty())
            {
                flagsH = kEditLabelH;
                bool isGlobal = sc->guiNode(gi)->Node->isGlobal;
                for (const auto& mf : modeDef.modeFlags)
                {
                    if (mf.visible != 0 &&
                        ((mf.visible == 1 && isGlobal) || (mf.visible == 2 && !isGlobal)))
                        continue;
                    numFlags++;
                }
                flagsH += kEditFlagH;
                for (const auto& mg : modeDef.modeGroups)
                {
                    if (mg.showFor >= 0) continue;
                    flagsH += kEditFlagH;
                    (void)mg;
                }
            }
        }

        const bool canClick = (nodeID == topmostUnderMouse);

        dl->AddRectFilled(ImVec2(px, py), ImVec2(px + pw, py + ph), kColPanelBg);
        dl->AddRectFilled(ImVec2(px, py), ImVec2(px + pw, py + kEditHeaderH * z), kColPanelHeader);
        dl->AddRect(ImVec2(px, py), ImVec2(px + pw, py + ph), kColPanelBorder, 0.f, 0, 1.f);

        if (headerFontSize >= 6.f)
        {
            float tx = px + 6.f * z;
            float ty = py + (kEditHeaderH * z - headerFontSize) * 0.5f;
            dl->AddText(pickFont(headerFontSize), headerFontSize, ImVec2(tx, ty),      kColPanelText, typeDef->name.c_str());
            dl->AddText(pickFont(headerFontSize), headerFontSize, ImVec2(tx + 1.f, ty), kColPanelText, typeDef->name.c_str());
        }

        // Red X close button (top-right)
        float xbSz = kDeleteBtnSize * z;
        ImVec2 xbMin(px + pw - xbSz - 2.f * z, py + 2.f * z);
        ImVec2 xbMax(xbMin.x + xbSz, xbMin.y + xbSz);
        dl->AddRectFilled(xbMin, xbMax, kColCloseBtnBg);
        float xpad = 3.f * z;
        dl->AddLine(ImVec2(xbMin.x + xpad, xbMin.y + xpad), ImVec2(xbMax.x - xpad, xbMax.y - xpad), IM_COL32(255, 255, 255, 255), 1.5f);
        dl->AddLine(ImVec2(xbMax.x - xpad, xbMin.y + xpad), ImVec2(xbMin.x + xpad, xbMax.y - xpad), IM_COL32(255, 255, 255, 255), 1.5f);

        // Blue "0" reset-to-defaults button (left of X close button)
        float rbSz = xbSz;
        ImVec2 rbMin(xbMin.x - rbSz - 3.f * z, py + 2.f * z);
        ImVec2 rbMax(rbMin.x + rbSz, rbMin.y + rbSz);
        dl->AddRectFilled(rbMin, rbMax, kColResetBtnBg);
        if (fontSize >= 6.f)
        {
            float fw = pickFont(fontSize)->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, "0").x;
            dl->AddText(pickFont(fontSize), fontSize,
                        ImVec2(rbMin.x + (rbSz - fw) * 0.5f, rbMin.y + (rbSz - fontSize) * 0.5f),
                        IM_COL32(255, 255, 255, 255), "0");
        }

        if (canClick &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
            mousePos.x >= xbMin.x && mousePos.x <= xbMax.x &&
            mousePos.y >= xbMin.y && mousePos.y <= xbMax.y)
        {
            closeEditPanel(nodeID);
            continue;
        }

        // Reset-to-defaults click on "0" button
        if (canClick &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
            mousePos.x >= rbMin.x && mousePos.x <= rbMax.x &&
            mousePos.y >= rbMin.y && mousePos.y <= rbMax.y)
        {
            sc->resetNodeToDefaults((DWORD)nodeID, (DWORD)nodeType, sc->guiNode(gi)->Node->isGlobal);
            for (auto it = paramSyncState.begin(); it != paramSyncState.end(); )
                it = ((uint32_t)(it->first >> 32) == (uint32_t)nodeID) ? paramSyncState.erase(it) : std::next(it);
        }

        // ── Node-type-specific header buttons (left of "0") ──────────────────
        // GMDLS: "E" copies envelope data, "L" copies loop data to internal clipboard.
        // ADSR:  "E" pastes envelope data.
        // Sampler: "L" pastes loop data.
        {
            float hbSz = rbSz;   // same height/width as the reset ("0") button
            float hbX  = rbMin.x; // we walk left from the left edge of "0"

            if (nodeType == GMDLS_ID)
            {
                int sampleIdx  = currentMode & 0xffff;

                // "L" – copy loop data for the currently selected GMDLS sample
                hbX -= hbSz + 3.f * z;
                ImVec2 lbMin(hbX, py + 2.f * z);
                ImVec2 lbMax(lbMin.x + hbSz, lbMin.y + hbSz);
                dl->AddRectFilled(lbMin, lbMax, IM_COL32(30, 160, 80, 255));
                if (fontSize >= 6.f)
                {
                    float fw = pickFont(fontSize)->CalcTextSizeA(fontSize, FLT_MAX, 0.f, "L").x;
                    dl->AddText(pickFont(fontSize), fontSize,
                                ImVec2(lbMin.x + (hbSz - fw) * 0.5f, lbMin.y + (hbSz - fontSize) * 0.5f),
                                IM_COL32(255, 255, 255, 255), "L");
                }

                // "E" – copy envelope data for the currently selected GMDLS sample
                hbX -= hbSz + 3.f * z;
                ImVec2 ebMin(hbX, py + 2.f * z);
                ImVec2 ebMax(ebMin.x + hbSz, ebMin.y + hbSz);
                dl->AddRectFilled(ebMin, ebMax, IM_COL32(30, 160, 80, 255));
                if (fontSize >= 6.f)
                {
                    float fw = pickFont(fontSize)->CalcTextSizeA(fontSize, FLT_MAX, 0.f, "E").x;
                    dl->AddText(pickFont(fontSize), fontSize,
                                ImVec2(ebMin.x + (hbSz - fw) * 0.5f, ebMin.y + (hbSz - fontSize) * 0.5f),
                                IM_COL32(255, 255, 255, 255), "E");
                }

                if (canClick && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                {
                    if (mousePos.x >= lbMin.x && mousePos.x <= lbMax.x &&
                        mousePos.y >= lbMin.y && mousePos.y <= lbMax.y)
                    {
                        const auto& ld       = GMDLS_LoopData[sampleIdx];
                        gmdlsLoopClip.loopStart  = ld.loopStart;
                        gmdlsLoopClip.loopEnd    = ld.loopEnd;
                        gmdlsLoopClip.loopType   = ld.loopType;
                        gmdlsLoopClip.bufferSize = (GMDLS_NumSamples[sampleIdx] > 0) ? GMDLS_NumSamples[sampleIdx] : 1;
                        gmdlsLoopClip.hasData    = true;
                    }
                    if (mousePos.x >= ebMin.x && mousePos.x <= ebMax.x &&
                        mousePos.y >= ebMin.y && mousePos.y <= ebMax.y)
                    {
                        const auto& ed       = GMDLS_EnvData[sampleIdx];
                        gmdlsEnvClip.attack    = ed.attack;
                        gmdlsEnvClip.decay     = ed.decay;
                        gmdlsEnvClip.sustain   = ed.sustain;
                        gmdlsEnvClip.release   = ed.release;
                        gmdlsEnvClip.hasData   = true;
                    }
                }
            }
            else if (nodeType == ADSR_ID)
            {
                // "E" – paste GMDLS envelope into Attack / Decay / Sustain / Release
                ImU32 btnCol = gmdlsEnvClip.hasData ? IM_COL32(30, 160, 80, 255) : IM_COL32(100, 100, 100, 180);
                hbX -= hbSz + 3.f * z;
                ImVec2 pebMin(hbX, py + 2.f * z);
                ImVec2 pebMax(pebMin.x + hbSz, pebMin.y + hbSz);
                dl->AddRectFilled(pebMin, pebMax, btnCol);
                if (fontSize >= 6.f)
                {
                    float fw = pickFont(fontSize)->CalcTextSizeA(fontSize, FLT_MAX, 0.f, "E").x;
                    dl->AddText(pickFont(fontSize), fontSize,
                                ImVec2(pebMin.x + (hbSz - fw) * 0.5f, pebMin.y + (hbSz - fontSize) * 0.5f),
                                IM_COL32(255, 255, 255, 255), "E");
                }
                if (gmdlsEnvClip.hasData && canClick && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                    mousePos.x >= pebMin.x && mousePos.x <= pebMax.x &&
                    mousePos.y >= pebMin.y && mousePos.y <= pebMax.y)
                {
                    double rawAttack  = adsrSecondsToRaw(gmdlsEnvClip.attack);
                    double rawDecay   = adsrSecondsToRaw(gmdlsEnvClip.decay);
                    double rawSustain = (double)gmdlsEnvClip.sustain;
                    double rawRelease = adsrSecondsToRaw(gmdlsEnvClip.release);
                    sc->setInputValue((DWORD)nodeID, ADSR_ATTACK,  rawAttack,  rawAttack);
                    sc->setInputValue((DWORD)nodeID, ADSR_DECAY,   rawDecay,   rawDecay);
                    sc->setInputValue((DWORD)nodeID, ADSR_SUSTAIN, rawSustain, rawSustain);
                    sc->setInputValue((DWORD)nodeID, ADSR_RELEASE, rawRelease, rawRelease);
                    // Invalidate sync state so the knobs refresh from new L/R values
                    const DWORD adsrParams[] = { ADSR_ATTACK, ADSR_DECAY, ADSR_SUSTAIN, ADSR_RELEASE };
                    for (DWORD pi : adsrParams)
                    {
                        uint64_t key = ((uint64_t)(uint32_t)nodeID << 32) | (uint64_t)pi;
                        paramSyncState.erase(key);
                    }
                    gmdlsEnvClip.hasData = false;
                }
            }
            else if (nodeType == SAMPLER_ID)
            {
                // "L" – paste GMDLS loop points into Loop Start / Loop End, update loop flag
                ImU32 btnCol = gmdlsLoopClip.hasData ? IM_COL32(30, 160, 80, 255) : IM_COL32(100, 100, 100, 180);
                hbX -= hbSz + 3.f * z;
                ImVec2 plbMin(hbX, py + 2.f * z);
                ImVec2 plbMax(plbMin.x + hbSz, plbMin.y + hbSz);
                dl->AddRectFilled(plbMin, plbMax, btnCol);
                if (fontSize >= 6.f)
                {
                    float fw = pickFont(fontSize)->CalcTextSizeA(fontSize, FLT_MAX, 0.f, "L").x;
                    dl->AddText(pickFont(fontSize), fontSize,
                                ImVec2(plbMin.x + (hbSz - fw) * 0.5f, plbMin.y + (hbSz - fontSize) * 0.5f),
                                IM_COL32(255, 255, 255, 255), "L");
                }
                if (gmdlsLoopClip.hasData && canClick && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                    mousePos.x >= plbMin.x && mousePos.x <= plbMax.x &&
                    mousePos.y >= plbMin.y && mousePos.y <= plbMax.y)
                {
                    uint32_t bsz    = (gmdlsLoopClip.bufferSize > 0) ? gmdlsLoopClip.bufferSize : 1u;
                    double rawStart = std::max(0.0, std::min(1.0, (double)gmdlsLoopClip.loopStart / (double)bsz));
                    // Snap to 1.0 when the loop end reaches the last original sample (loopEnd+2 >= bufferSize).
                    // The Sampler core clamps the position to length-1 anyway, so this is safe and
                    // produces a shared 1.0 constant rather than many buffer-size-dependent 0.999x values.
                    double rawEnd = (gmdlsLoopClip.loopEnd + 2 >= bsz)
                        ? 1.0
                        : std::max(0.0, std::min(1.0, (double)gmdlsLoopClip.loopEnd / (double)bsz));
                    sc->setInputValue((DWORD)nodeID, SAMPLER_LOOPSTART, rawStart, rawStart);
                    sc->setInputValue((DWORD)nodeID, SAMPLER_LOOPEND,   rawEnd,   rawEnd);
                    DWORD loopFlag = (gmdlsLoopClip.loopType != 0) ? (DWORD)SAMPLER_LOOP : 0u;
                    sc->setInputMode((DWORD)nodeID, SAMPLER_MODE, loopFlag, (DWORD)SAMPLER_LOOP);
                    // Invalidate sync state so the knobs refresh from new values
                    const DWORD samplerParams[] = { SAMPLER_LOOPSTART, SAMPLER_LOOPEND };
                    for (DWORD pi : samplerParams)
                    {
                        uint64_t key = ((uint64_t)(uint32_t)nodeID << 32) | (uint64_t)pi;
                        paramSyncState.erase(key);
                    }
                    gmdlsLoopClip.hasData = false;
                }
            }
        }

        // Separator line under header
        float sepY = py + kEditHeaderH * z;
        dl->AddLine(ImVec2(px, sepY), ImVec2(px + pw, sepY), kColPanelBorder, 1.f);

        // ── Parameter rows ──
        float curY = sepY;
        bool runOnce = (isConstant || isVoiceInput); // these nodes always expose exactly one knob row
        for (int i = runOnce ? 0 : paramStart;
             runOnce ? (i < 1) : (i < paramEnd && i < (int)typeDef->inputs.size());
             i++)
        {
            DWORD paramIdx = isConstant ? (DWORD)-1 : (DWORD)i;
            const InputDef& inputDef = isSignalRange ? signalRangeDef : typeDef->inputs[i];
            float range = (float)inputDef.range;
            if (range <= 0.f) range = 128.f;
            float minVal  = (float)inputDef.minVal;
            float maxVal  = (float)inputDef.maxVal;
            float valRange = maxVal - minVal;   // used for needle normalization only

            // getInputValue returns raw stored value (value/range convention).
            // Display value = rawL * range, which maps to [minVal..maxVal].
            // e.g. Transpose: rawL=0 → valL=0 (center of -64..64).
            // For CONSTANT_ID, paramIdx=(DWORD)-1 and range=1 so rawL IS the display value.
            float rawL = (float)sc->getInputValue((DWORD)nodeID, paramIdx, 0);
            float rawR = (float)sc->getInputValue((DWORD)nodeID, paramIdx, 1);
            float valL = rawL * range;
            float valR = rawR * range;

            // Lazy-init sync state from value equality on first encounter
            uint64_t syncKey = ((uint64_t)(uint32_t)nodeID << 32) | (uint64_t)(uint32_t)paramIdx;
            if (paramSyncState.find(syncKey) == paramSyncState.end())
                paramSyncState[syncKey] = (std::abs(rawL - rawR) < 0.0001f);
            bool synced = paramSyncState[syncKey];

            // Separator line
            dl->AddLine(ImVec2(px, curY), ImVec2(px + pw, curY), kColPanelBorder, 0.5f);

            // Row geometry: left column (label+sync), right area (two knobs)
            float rowH   = (kEditKnobDiam) * z;
            float knobR  = kEditKnobDiam * 0.5f * z;
            float bodyR  = knobR * (17.f / 25.f);
            float needleTipR = knobR * 0.82f;
            float leftColW   = 80.f * z;
            float rightAreaX = px + leftColW;
            float rightAreaW = pw - leftColW;
            float knobCY     = curY + rowH * 0.5f;

            // Left column: label + sync checkbox
            if (fontSize >= 6.f)
                dl->AddText(pickFont(fontSize), fontSize, ImVec2(px + 6.f * z, curY + 2.f * z), kColPanelText, inputDef.name.c_str());

            if (!inputDef.singleInput && fontSize >= 6.f)
            {
                float cbSz = kEditCheckboxSz * z;
                float cbX  = px + 6.f * z;
                float cbY  = curY + (kEditLabelH + 2.f) * z;
                ImVec2 cbMin(cbX, cbY);
                drawCheckbox(dl, cbMin, cbSz, synced, z);
                dl->AddText(pickFont(fontSize * 0.9f), fontSize * 0.9f,
                            ImVec2(cbMin.x + cbSz + 3.f * z, cbY), kColPanelText, "Sync");

                if (canClick &&
                    ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                    mousePos.x >= cbMin.x && mousePos.x <= cbMin.x + cbSz + 35.f * z &&
                    mousePos.y >= cbMin.y && mousePos.y <= cbMin.y + cbSz)
                {
                    bool newSynced = !synced;
                    paramSyncState[syncKey] = newSynced;
                    if (newSynced)
                        sc->setInputValue((DWORD)nodeID, paramIdx, (double)rawL, (double)rawL);
                }
            }

            // Right area: left knob and right knob
            float slotW    = rightAreaW * 0.5f;
            float knobL_cx = rightAreaX + knobR + 4.f * z;
            float knobR_cx = rightAreaX + slotW + knobR + 4.f * z;

            bool showModNeedle = !isConstant && (sc->inputIsModulated((DWORD)nodeID, paramIdx) || isVoiceInput);
            int sigInp = (nodeType == MIDISIGNAL_ID) ? -3 : (nodeType > CONSTANT_ID) ? -4 : (int)paramIdx;

            // Left knob
            {
                ImVec2 center(knobL_cx, knobCY);
                float normL = (valRange > 0.f) ? std::max(0.f, std::min(1.f, (valL - minVal) / valRange)) : 0.f;
                float normModL = 0.f;
                if (showModNeedle)
                {
                    double liveL = sc->getNodeSignal((DWORD)nodeID, 0, sigInp);
                    normModL = (valRange > 0.f) ? std::max(0.f, std::min(1.f, ((float)(liveL * range) - minVal) / valRange)) : 0.f;
                }
                Widgets::drawKnob(dl, center, bodyR, knobR, needleTipR, normL, normModL, showModNeedle, 255, z);

                float dxm = mousePos.x - center.x, dym = mousePos.y - center.y;
                if (canClick && dxm*dxm + dym*dym <= knobR*knobR)
                {
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                    {
                        if (isConstant)
                            sc->setInputValue((DWORD)nodeID, paramIdx, 0.0, synced ? 0.0 : (double)rawR);
                        else
                        {
                            double defL, defR;
                            sc->getNodeInputDefault((DWORD)nodeType, (DWORD)i, sc->guiNode(gi)->Node->isGlobal, defL, defR);
                            sc->setInputValue((DWORD)nodeID, paramIdx, defL, synced ? defL : (double)rawR);
                        }
                        knobDragNodeID = -1; knobDragParam = -1;
                    }
                    else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                    {
                        knobDragNodeID = nodeID; knobDragParam = i;
                        knobDragIsRight = false; knobDragAccum = 0.f;
                    }
                }
                if (knobDragNodeID == nodeID && knobDragParam == i && !knobDragIsRight &&
                    ImGui::IsMouseDragging(ImGuiMouseButton_Left))
                {
                    float delta = -io.MouseDelta.y * 0.5f;
                    float quantStep;
                    if (isSignalRange) { delta /= 128.f; quantStep = ctrlHeld ? (1.f/(128.f*128.f)) : (1.f/128.f); }
                    else               { quantStep = ctrlHeld ? (1.f/128.f) : 1.f; if (ctrlHeld) delta /= 128.f; }
                    knobDragAccum += delta;
                    int stepCount = (int)(knobDragAccum / quantStep);
                    if (stepCount != 0)
                    {
                        float applied = (float)stepCount * quantStep;
                        valL = std::max(minVal, std::min(maxVal, valL + applied));
                        knobDragAccum -= applied;
                        sc->setInputValue((DWORD)nodeID, paramIdx, (double)(valL/range),
                                          synced ? (double)(valL/range) : (double)(valR/range));
                    }
                }

                if (fontSize >= 6.f)
                {
                    Widgets::KnobLabel vlbl = Widgets::formatKnobValue(valL, range, inputDef.displayMapping, currentMode, nodeType);
                    float valFontSz = fontSize * 0.85f;
                    float valX = center.x + knobR + 3.f * z;
                    if (vlbl.line2.empty())
                        dl->AddText(pickFont(valFontSz), valFontSz, ImVec2(valX, center.y - valFontSz * 0.5f), kColPanelDimText, vlbl.line1.c_str());
                    else
                    {
                        dl->AddText(pickFont(valFontSz), valFontSz, ImVec2(valX, center.y - valFontSz),             kColPanelDimText, vlbl.line1.c_str());
                        dl->AddText(pickFont(valFontSz), valFontSz, ImVec2(valX, center.y), kColPanelDimText, vlbl.line2.c_str());
                    }
                }
            }

            // Right knob (stereo only)
            if (!inputDef.singleInput)
            {
                ImVec2 center(knobR_cx, knobCY);
                unsigned int knobAlpha = synced ? 128u : 255u;

                float normR = (valRange > 0.f) ? std::max(0.f, std::min(1.f, (valR - minVal) / valRange)) : 0.f;
                float normModR = 0.f;
                if (showModNeedle)
                {
                    double liveR = sc->getNodeSignal((DWORD)nodeID, 1, sigInp);
                    normModR = (valRange > 0.f) ? std::max(0.f, std::min(1.f, ((float)(liveR * range) - minVal) / valRange)) : 0.f;
                }
                Widgets::drawKnob(dl, center, bodyR, knobR, needleTipR, normR, normModR, showModNeedle, knobAlpha, z);

                if (!synced)
                {
                    float dxm = mousePos.x - center.x, dym = mousePos.y - center.y;
                    if (canClick && dxm*dxm + dym*dym <= knobR*knobR)
                    {
                        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                        {
                            if (isConstant)
                                sc->setInputValue((DWORD)nodeID, paramIdx, (double)rawL, 0.0);
                            else
                            {
                                double defL, defR;
                                sc->getNodeInputDefault((DWORD)nodeType, (DWORD)i, sc->guiNode(gi)->Node->isGlobal, defL, defR);
                                sc->setInputValue((DWORD)nodeID, paramIdx, (double)rawL, defR);
                            }
                            knobDragNodeID = -1; knobDragParam = -1;
                        }
                        else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                        {
                            knobDragNodeID = nodeID; knobDragParam = i;
                            knobDragIsRight = true; knobDragAccum = 0.f;
                        }
                    }
                    if (knobDragNodeID == nodeID && knobDragParam == i && knobDragIsRight &&
                        ImGui::IsMouseDragging(ImGuiMouseButton_Left))
                    {
                        float delta = -io.MouseDelta.y * 0.5f;
                        float quantStep;
                        if (isSignalRange) { delta /= 128.f; quantStep = ctrlHeld ? (1.f/(128.f*128.f)) : (1.f/128.f); }
                        else               { quantStep = ctrlHeld ? (1.f/128.f) : 1.f; if (ctrlHeld) delta /= 128.f; }
                        knobDragAccum += delta;
                        int stepCount = (int)(knobDragAccum / quantStep);
                        if (stepCount != 0)
                        {
                            float applied = (float)stepCount * quantStep;
                            valR = std::max(minVal, std::min(maxVal, valR + applied));
                            knobDragAccum -= applied;
                            sc->setInputValue((DWORD)nodeID, paramIdx, (double)(valL/range), (double)(valR/range));
                        }
                    }
                }

                if (fontSize >= 6.f)
                {
                    Widgets::KnobLabel vlbl = Widgets::formatKnobValue(valR, range, inputDef.displayMapping, currentMode, nodeType);
                    float valFontSz = fontSize * 0.85f;
                    float valX = center.x + knobR + 3.f * z;
                    ImU32 valCol = (kColPanelDimText & 0x00FFFFFF) | ((unsigned int)(50 * knobAlpha / 255) << 24);
                    // reuse alpha scaling more simply:
                    unsigned int txtAlpha = knobAlpha;
                    ImU32 dimCol = IM_COL32(50, 50, 55, txtAlpha);
                    if (vlbl.line2.empty())
                        dl->AddText(pickFont(valFontSz), valFontSz, ImVec2(valX, center.y - valFontSz * 0.5f), dimCol, vlbl.line1.c_str());
                    else
                    {
                        dl->AddText(pickFont(valFontSz), valFontSz, ImVec2(valX, center.y - valFontSz),  dimCol, vlbl.line1.c_str());
                        dl->AddText(pickFont(valFontSz), valFontSz, ImVec2(valX, center.y), dimCol, vlbl.line2.c_str());
                    }
                }
            }

            curY += rowH;
        }

        if (modeInputIdx >= 0 && modeInputIdx < (int)typeDef->inputs.size())
        {
            const InputDef& modeDef = typeDef->inputs[modeInputIdx];
            bool isGlobal = sc->guiNode(gi)->Node->isGlobal;

            if (!modeDef.modeGroups.empty() || !modeDef.modeFlags.empty())
            {
                dl->AddLine(ImVec2(px, curY), ImVec2(px + pw, curY), kColPanelBorder, 0.5f);

                if (fontSize >= 6.f)
                    dl->AddText(pickFont(fontSize), fontSize, ImVec2(px + 6.f * z, curY + 2.f * z), kColPanelText, "Flags");
                curY += kEditLabelH * z;

                int currentBits = sc->getInputMode((DWORD)nodeID, (DWORD)modeInputIdx);

                // Mode groups (draw as combo-box / dropdown)
                int groupIdx = 0;
                for (const auto& mg : modeDef.modeGroups)
                {
                    if (mg.showFor >= 0) { groupIdx++; continue; } // rendered by custom widget
                    int groupVal = (currentBits & (int)mg.mask) >> mg.shift;
                    const char* activeName = "???";
                    int activeIdx = 0;
                    for (int j = 0; j < (int)mg.items.size(); j++)
                    {
                        if (mg.items[j].value == groupVal)
                        {
                            activeName = mg.items[j].name.c_str();
                            activeIdx = j;
                        }
                    }

                    // Draw combo-box button
                    float btnX = px + 6.f * z;
                    float btnW = pw - 12.f * z;
                    float btnH = (kEditFlagH - 2.f) * z;
                    float btnY = curY + 1.f * z;
                    ImVec2 btnMin(btnX, btnY);
                    ImVec2 btnMax(btnX + btnW, btnY + btnH);
                    bool hov = mousePos.x >= btnMin.x && mousePos.x <= btnMax.x &&
                               mousePos.y >= btnMin.y && mousePos.y <= btnMax.y;
                    dl->AddRectFilled(btnMin, btnMax, hov ? IM_COL32(60, 60, 70, 255) : IM_COL32(40, 40, 48, 255));
                    dl->AddRect(btnMin, btnMax, IM_COL32(120, 120, 130, 255), 0.f, 0, 1.f);

                    // Label text inside button
                    if (fontSize >= 6.f)
                    {
                        char label[128];
                        snprintf(label, sizeof(label), "%s: %s", mg.name.c_str(), activeName);
                        float labelFontSz = fontSize * 0.9f;
                        float labelY = btnY + (btnH - labelFontSz) * 0.5f;
                        dl->AddText(pickFont(labelFontSz), labelFontSz, ImVec2(btnX + 4.f * z, labelY),
                                    IM_COL32(220, 220, 230, 255), label);
                    }

                    // Drop arrow on right side
                    {
                        float arrMidX = btnMax.x - 10.f * z;
                        float arrMidY = btnY + btnH * 0.5f;
                        float arrHalf = 4.f * z;
                        dl->AddTriangleFilled(
                            ImVec2(arrMidX - arrHalf, arrMidY - arrHalf * 0.5f),
                            ImVec2(arrMidX + arrHalf, arrMidY - arrHalf * 0.5f),
                            ImVec2(arrMidX, arrMidY + arrHalf * 0.5f),
                            IM_COL32(200, 200, 210, 255));
                    }

                    // Open popup on click
                    char popupID[64];
                    snprintf(popupID, sizeof(popupID), "##mg_%d_%d", nodeID, groupIdx);

                    if (canClick && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && hov)
                        ImGui::OpenPopup(popupID);

                    // Popup list — capped at max 8 visible items, scrollbar if more.
                    ImGui::PushFont(pickFont(fontSize));
                    {
                        float fontScale = fontSize / ImGui::GetFont()->FontSize;
                        float itemH = fontSize + ImGui::GetStyle().ItemSpacing.y * fontScale;
                        float padY  = ImGui::GetStyle().WindowPadding.y * 2.f;
                        float scrollW = ImGui::GetStyle().ScrollbarSize;
                        float popupW  = btnW + scrollW;
                        float popupH  = itemH * std::min(8, (int)mg.items.size()) + padY;
                        ImGui::SetNextWindowSize(ImVec2(popupW, popupH), ImGuiCond_Always);
                        float screenH = ImGui::GetIO().DisplaySize.y;
                        if (btnMax.y + popupH > screenH)
                            ImGui::SetNextWindowPos(ImVec2(btnMin.x, btnMin.y), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
                        else
                            ImGui::SetNextWindowPos(ImVec2(btnMin.x, btnMax.y), ImGuiCond_Always, ImVec2(0.0f, 0.0f));
                    }
                    if (ImGui::BeginPopup(popupID))
                    {
                        float fontScale = fontSize / ImGui::GetFont()->FontSize;
                        ImGui::SetWindowFontScale(fontScale);
                        float itemH = fontSize + ImGui::GetStyle().ItemSpacing.y * fontScale;
                        ImGuiListClipper clipper;
                        clipper.Begin((int)mg.items.size(), itemH);
                        clipper.IncludeItemByIndex(activeIdx); // always render selected item
                        while (clipper.Step())
                        {
                            for (int j = clipper.DisplayStart; j < clipper.DisplayEnd; j++)
                            {
                                bool selected = (j == activeIdx);
                                if (ImGui::Selectable(mg.items[j].name.c_str(), selected, 0, ImVec2(btnW, 0)))
                                {
                                    int newBits = (currentBits & ~(int)mg.mask) | (mg.items[j].value << mg.shift);
                                    sc->setInputMode((DWORD)nodeID, (DWORD)modeInputIdx, (DWORD)newBits, (DWORD)mg.mask);
                                    currentBits = newBits;
                                }
                                if (selected)
                                    ImGui::SetItemDefaultFocus(); // focus/center the selected item
                            }
                        }
                        ImGui::EndPopup();
                    }
                    ImGui::PopFont();

                    curY += kEditFlagH * z;
                    groupIdx++;
                }

                // Mode flags as inline checkboxes
                float flagX = px + 6.f * z;
                for (const auto& mf : modeDef.modeFlags)
                {
                    if (mf.visible != 0)
                    {
                        if ((mf.visible == 1 && isGlobal) || (mf.visible == 2 && !isGlobal))
                            continue;
                    }

                    bool flagSet = (currentBits & mf.value) != 0;
                    float cbSz = kEditCheckboxSz * z;

                    // Wrap to next line if needed
                    ImVec2 ts = ImGui::CalcTextSize(mf.name.c_str());
                    float tscale = (fontSize * 0.9f) / ImGui::GetFontSize();
                    float itemW = cbSz + 4.f * z + ts.x * tscale + 8.f * z;
                    if (flagX + itemW > px + pw - 4.f * z)
                    {
                        flagX = px + 6.f * z;
                        curY += kEditFlagH * z;
                    }

                    float cbY = curY + 1.f * z;
                    ImVec2 cbMin(flagX, cbY);
                    drawCheckbox(dl, cbMin, cbSz, flagSet, z);
                    if (fontSize >= 6.f)
                    {
                        dl->AddText(pickFont(fontSize * 0.9f), fontSize * 0.9f,
                                    ImVec2(cbMin.x + cbSz + 2.f * z, cbY), kColPanelDimText, mf.name.c_str());
                    }

                    // Click checkbox
                    if (canClick &&
                        ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                        mousePos.x >= cbMin.x && mousePos.x <= cbMin.x + itemW &&
                        mousePos.y >= cbMin.y && mousePos.y <= cbMin.y + cbSz)
                    {
                        int newBits;
                        if (flagSet)
                            newBits = currentBits & ~mf.value;
                        else
                            newBits = currentBits | mf.value;
                        sc->setInputMode((DWORD)nodeID, (DWORD)modeInputIdx, (DWORD)newBits, 0xffffffff);
                        currentBits = newBits;
                    }

                    flagX += itemW;
                }
            }
        }

        // ── VoiceManager: Arpeggiator editor ──
        if (isVoiceManager)
        {
            // The inline-flags drawing loop never advances curY past the last
            // checkbox row, so we must do it here before the separator line.
            curY += kEditFlagH * z;
            dl->AddLine(ImVec2(px, curY), ImVec2(px + pw, curY), kColPanelBorder, 0.5f);
            curY += 4.f * z;
            ArpEditor::draw(nodeID, z, ImVec2(px + 4.f * z, curY),
                            pickFont(fontSize * 0.9f), fontSize * 0.9f, canClick);
            curY += ArpEditor::kTotalH * z + 4.f * z;
        }

        // ── TriggerSequencer: Max Patterns, BPM sync, then N rows of 8L+8R tick cells ──
        if (nodeType == TRIGGERSEQ_ID)
        {
            Widgets::EditPanelCtx ctx{ dl, nodeID, px, pw, z, fontSize, mousePos, canClick };
            Widgets::drawTriggerSeqPanel(ctx, curY, sc);
        }

        // ── TextToSpeech (SAPI): multiline text entry + Speak button ──
        if (nodeType == SAPI_ID)
        {
            Widgets::EditPanelCtx ctx{ dl, nodeID, px, pw, z, fontSize, mousePos, canClick };
            Widgets::drawSAPIPanel(ctx, curY, sc, textEditBuffers);
        }

        // ── Sample Recorder: single "Record Time" knob (value in mode bits [31:12]) ──
        if (nodeType == SAMPLEREC_ID)
        {
            float normRec = (float)((unsigned)currentMode >> 12) / 524288.f;
            normRec = std::min(1.f, std::max(0.f, normRec));

            float rowH       = kEditKnobDiam * z;
            float knobR      = kEditKnobDiam * 0.5f * z;
            float bodyR      = knobR * (17.f / 25.f);
            float needleTipR = knobR * 0.82f;
            float cx = px + pw * 0.5f;
            float cy = curY + rowH * 0.5f;

            dl->AddLine(ImVec2(px, curY), ImVec2(px + pw, curY), kColPanelBorder, 0.5f);
            if (fontSize >= 6.f)
                dl->AddText(pickFont(fontSize), fontSize,
                            ImVec2(px + 6.f * z, curY + 2.f * z), kColPanelText, "Record Time");

            Widgets::drawKnob(dl, ImVec2(cx, cy), bodyR, knobR, needleTipR, normRec, 0.f, false, 255, z);

            if (fontSize >= 6.f)
            {
                Widgets::KnobLabel vlbl = Widgets::formatKnobValue(normRec * 128.0, 128.0, 11, 0, SAMPLEREC_ID);
                float valFontSz = fontSize * 0.85f;
                float valX = cx + knobR + 3.f * z;
                if (vlbl.line2.empty())
                    dl->AddText(pickFont(valFontSz), valFontSz,
                                ImVec2(valX, cy - valFontSz * 0.5f), kColPanelDimText, vlbl.line1.c_str());
                else
                {
                    dl->AddText(pickFont(valFontSz), valFontSz,
                                ImVec2(valX, cy - valFontSz),       kColPanelDimText, vlbl.line1.c_str());
                    dl->AddText(pickFont(valFontSz), valFontSz,
                                ImVec2(valX, cy),                   kColPanelDimText, vlbl.line2.c_str());
                }
            }

            // Hit-test: click to start drag, double-click to reset to default
            float dxm = mousePos.x - cx, dym = mousePos.y - cy;
            if (canClick && dxm*dxm + dym*dym <= knobR*knobR)
            {
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                {
                    DWORD defSamples = (DWORD)(0.125f * 524288.f); // ≈1.5 s default
                    sc->setInputMode((DWORD)nodeID, SAMPLEREC_MODE, defSamples << 12, 0xFFFFF000);
                    knobDragNodeID = -1; knobDragParam = -1;
                }
                else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                {
                    knobDragNodeID = nodeID; knobDragParam = SAMPLEREC_MODE;
                    knobDragIsRight = false; knobDragAccum = 0.f;
                }
            }
            if (knobDragNodeID == nodeID && knobDragParam == SAMPLEREC_MODE && !knobDragIsRight &&
                ImGui::IsMouseDragging(ImGuiMouseButton_Left))
            {
                float delta = -io.MouseDelta.y * 0.5f;
                float quantStep = ctrlHeld ? (1.f / 128.f) : 1.f;
                if (ctrlHeld) delta /= 128.f;
                knobDragAccum += delta;
                int stepCount = (int)(knobDragAccum / quantStep);
                if (stepCount != 0)
                {
                    float applied  = (float)stepCount * quantStep;
                    knobDragAccum -= applied;
                    float newValL = std::min(128.f, std::max(0.f, normRec * 128.f + applied));
                    DWORD newSamples = (DWORD)(newValL / 128.f * 524288.f);
                    sc->setInputMode((DWORD)nodeID, SAMPLEREC_MODE, newSamples << 12, 0xFFFFF000);
                }
            }
            curY += rowH;
        }

        // ── Signal Visualizer: VU meter or oscilloscope ──
        if (nodeType == (int)SIGNAL_VISUALIZER_ID)
        {
            Widgets::EditPanelCtx ctx{ dl, nodeID, px, pw, z, fontSize, mousePos, canClick };
            Widgets::drawSignalVisualizerPanel(ctx, curY, sc);
        }
    }
}

void NodeCanvas::drawRubberBand(ImDrawList* dl)
{
    if (!isRubberBanding)
        return;

    ImVec2 rMin(std::min(rubberBandStart.x, rubberBandCurrent.x),
                std::min(rubberBandStart.y, rubberBandCurrent.y));
    ImVec2 rMax(std::max(rubberBandStart.x, rubberBandCurrent.x),
                std::max(rubberBandStart.y, rubberBandCurrent.y));

    dl->AddRectFilled(rMin, rMax, colorRubberBandFill());
    dl->AddRect(rMin, rMax, colorRubberBandBorder(), 0.f, 0, 1.f);
}

// ── Pan/Zoom (with drag guard) ───────────────────────────────────────────

void NodeCanvas::handlePanZoom(const ImVec2& canvasPos, const ImVec2& canvasSize)
{
    ImGuiIO& io = ImGui::GetIO();

    // Zoom with mouse wheel
    if (canvasHovered && io.MouseWheel != 0.f)
    {
        float oldZoom = zoom;
        zoom *= (io.MouseWheel > 0) ? 1.1f : (1.f / 1.1f);
        zoom = std::max(0.03f, std::min(zoom, 5.0f));

        // Zoom toward mouse position
        ImVec2 mouseRel = ImVec2(io.MousePos.x - canvasPos.x,
                                  io.MousePos.y - canvasPos.y);
        float zoomRatio = zoom / oldZoom;
        offsetX = mouseRel.x / zoom - (mouseRel.x / oldZoom - offsetX);
        offsetY = mouseRel.y / zoom - (mouseRel.y / oldZoom - offsetY);
    }

    // Pan with right mouse button drag — guard against node dragging and context menu
    if (canvasHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right) && !isDragging && !showContextMenu)
    {
        isPanning = true;
        didPan = false;
        panStart = io.MousePos;
    }
    if (isPanning)
    {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Right))
        {
            ImVec2 delta = ImVec2(io.MousePos.x - panStart.x, io.MousePos.y - panStart.y);
            if (std::abs(delta.x) > 2.f || std::abs(delta.y) > 2.f)
                didPan = true;
            offsetX += delta.x / zoom;
            offsetY += delta.y / zoom;
            panStart = io.MousePos;
        }
        else
        {
            isPanning = false;
        }
    }
}

// ── Node Drawing ─────────────────────────────────────────────────────────

bool NodeCanvas::drawNode(ImDrawList* dl, int guiIndex, const ImVec2& canvasOrigin)
{
    SynthController* sc = SynthController::instance();
    if (!sc) return false;

    int nodeID = guiIndex;
    double nx = sc->guiNode(guiIndex)->X;
    double ny = sc->guiNode(guiIndex)->Y;
    bool isGlobal = sc->guiNode(guiIndex)->Node->isGlobal;
    int numSignals = effectiveInputCount(guiIndex);
    int numReq = sc->gnNodeReqSignals(guiIndex);
    int nodeType = sc->guiNode(guiIndex)->Node->id;
    bool hasEditBtn = nodeHasEditButton(guiIndex);
    bool hasAddInput = (nodeType == MULTIADD_ID || nodeType == NOTECONTROLLER_ID);
    bool hasChannelBtns = (nodeType == CHANNELROOT_ID);

    ImVec2 pos = nodeScreenPos(nx, ny, canvasOrigin);
    float w = kNodeWidth * zoom;
    float h = nodeHeight(numSignals, hasEditBtn, hasAddInput, hasChannelBtns) * zoom;

    bool isSelected = selectedNodeIDs.count(nodeID) > 0;
    bool isMuted = mutedNodeIDs.count(nodeID) > 0;

    // Node background — selected nodes get gold bg
    ImU32 bgColor = isSelected ? colorSelectedNode()
                               : (isGlobal ? colorGlobalNode() : colorVoiceNode());
    ImU32 borderColor = colorNodeBorder();
    ImU32 textColor = colorNodeText();

    if (isMuted)
    {
        bgColor = withMuteAlpha(bgColor);
        borderColor = withMuteAlpha(borderColor);
        textColor = withMuteAlpha(textColor);
    }

    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), bgColor, 2.f * zoom);

    // Selection: gold 2px border; normal: 1px black border
    if (isSelected)
    {
        ImU32 selBorder = isMuted ? withMuteAlpha(colorSelectedNode()) : colorSelectedNode();
        dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), selBorder, 2.f * zoom, 0, 2.f);
    }
    else
    {
        dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), borderColor, 2.f * zoom, 0, 1.f);
    }

    // VoiceManager: pulsating greenish frame when it has active voices
    if (nodeType == VOICEMANAGER_ID)
    {
        auto it = liveDataCache.find(nodeID);
        if (it != liveDataCache.end() && it->second.voiceCount > 0)
        {
            float t = (float)ImGui::GetTime();
            float pulse = 0.4f + 0.6f * (0.5f + 0.5f * sinf(t * 10.f));
            int g = (int)(128 + 127 * pulse);
            ImU32 pulseCol = IM_COL32(64, g, 64, 255);
            dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), pulseCol, 2.f * zoom, 0, 5.f);
        }
    }

    // ChannelRoot: same pulsating greenish frame when the channel has sound activity (n->v[0] != 0)
    if (nodeType == CHANNELROOT_ID)
    {
        auto it = liveDataCache.find(nodeID);
        if (it != liveDataCache.end() && it->second.channelActive)
        {
            float t = (float)ImGui::GetTime();
            float pulse = 0.4f + 0.6f * (0.5f + 0.5f * sinf(t * 10.f));
            int g = (int)(128 + 127 * pulse);
            ImU32 pulseCol = IM_COL32(64, g, 64, 255);
            dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), pulseCol, 2.f * zoom, 0, 5.f);
        }
    }

    // Red X delete button (top-left corner)
    // Only SynthRoot/ChannelRoot/NoteController are protected; Voice Manager is deletable.
    bool isStructural = (nodeType >= 0 && nodeType <= (int)NOTECONTROLLER_ID);
    if (!isStructural)
    {
        float xbtnSz = kDeleteBtnSize * zoom;
        float xInset = 2.f * zoom;
        ImVec2 xMin(pos.x + xInset, pos.y + xInset);
        ImVec2 xMax(pos.x + xInset + xbtnSz, pos.y + xInset + xbtnSz);

        // Red background square
        ImU32 xBg = isMuted ? withMuteAlpha(IM_COL32(200, 40, 40, 255)) : IM_COL32(200, 40, 40, 255);
        dl->AddRectFilled(xMin, xMax, xBg);

        // White X lines
        float pad = 3.f * zoom;
        ImU32 xLineCol = isMuted ? withMuteAlpha(IM_COL32(255, 255, 255, 255)) : IM_COL32(255, 255, 255, 255);
        dl->AddLine(ImVec2(xMin.x + pad, xMin.y + pad), ImVec2(xMax.x - pad, xMax.y - pad), xLineCol, 1.5f);
        dl->AddLine(ImVec2(xMax.x - pad, xMin.y + pad), ImVec2(xMin.x + pad, xMax.y - pad), xLineCol, 1.5f);

        // Hit-test X button
        ImGuiIO& io = ImGui::GetIO();
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !isWireDragging && !mouseOverEditPanel && canvasHovered
                && hitTestNode(io.MousePos, canvasOrigin) == nodeID)
        {
            ImVec2 mpos = io.MousePos;
            if (mpos.x >= xMin.x && mpos.x <= xMax.x &&
                mpos.y >= xMin.y && mpos.y <= xMax.y)
            {
                sc->killVoices();
                // If this node is selected, delete all selected nodes
                if (isSelected && !selectedNodeIDs.empty())
                {
                    std::vector<int> toDelete(selectedNodeIDs.begin(), selectedNodeIDs.end());
                    for (int id : toDelete)
                    {
                        int gi = id;
                        int tp = (gi >= 0) ? sc->guiNode(gi)->Node->id : -1;
                        if (tp >= 0 && tp <= (int)NOTECONTROLLER_ID) continue;
                        deleteNodeMaybeSmart(id, (int)toDelete.size() == 1);
                    }
                    selectedNodeIDs.clear();
                }
                else
                {
                    // Delete just this node (smart reconnect when applicable)
                    deleteNodeMaybeSmart(nodeID, true);
                    selectedNodeIDs.erase(nodeID);
                }
                syncSelectionToCore();
                return true; // node deleted — outer loop must stop
            }
        }
    }

    // Header text — bold and slightly larger
    const NodeTypeDef* typeDef = NodeConfig::instance().getNodeType(nodeType);
    const char* displayName = typeDef ? typeDef->name.c_str() : "???";

    // ChannelRoot always shows "Channel N"; other nodes use custom name if set
    std::string customName = sc->guiNode(guiIndex)->Name;
    char channelLabel[32];
    if (nodeType == CHANNELROOT_ID)
    {
        int ch1 = sc->guiNode(guiIndex)->FixedChannel + 1;
        snprintf(channelLabel, sizeof(channelLabel), "Channel %d", ch1);
        displayName = channelLabel;
    }
    else if (!customName.empty())
        displayName = customName.c_str();

    float fontSize = 12.f * zoom;         // body text size
    float headerFontSize = 15.f * zoom;   // header is larger
    if (headerFontSize >= 6.f)
    {
        // Draw header text twice offset by 1px for faux bold
        ImVec2 textSize = ImGui::CalcTextSize(displayName);
        float textScale = headerFontSize / ImGui::GetFontSize();
        float headerTextW = textSize.x * textScale;
        // Center in header; reserve left margin for VU meter on SynthRoot/ChannelRoot
        float leftMargin = (nodeType == SYNTHROOT_ID || nodeType == CHANNELROOT_ID)
            ? (2.f * 6.f + 1.f + 4.f) * zoom : 0.f;
        float textX = pos.x + leftMargin + (w - leftMargin - headerTextW) * 0.5f;
        float textY = pos.y + (kHeaderHeight * zoom - headerFontSize) * 0.5f;
        // Faux bold: draw at +0 and +1 pixel offset
        dl->AddText(pickFont(headerFontSize), headerFontSize, ImVec2(textX, textY), textColor, displayName);
        dl->AddText(pickFont(headerFontSize), headerFontSize, ImVec2(textX + 1.f, textY), textColor, displayName);
    }

    // VU meter on header left (SynthRoot / ChannelRoot) — black background
    if (nodeType == SYNTHROOT_ID || nodeType == CHANNELROOT_ID)
    {
        auto it = liveDataCache.find(nodeID);
        if (it != liveDataCache.end())
        {
            float vuW = 6.f * zoom;
            float vuH = (kHeaderHeight - 4.f) * zoom;
            float vuInset = 2.f * zoom;
            float vuX = pos.x + vuInset;
            float vuY = pos.y + 2.f * zoom;
            ImVec2 vuMin(vuX, vuY);
            ImVec2 vuMax(vuX + 2.f * vuW + 1.f * zoom, vuY + vuH);

            dl->AddRectFilled(vuMin, vuMax, IM_COL32(0, 0, 0, 255));

            // Left bar
            float lvlL = std::min(it->second.vuL, 1.f);
            float barHL = lvlL * vuH;
            ImU32 colL = (lvlL < 0.85f) ? IM_COL32(40, 200, 40, 200) : IM_COL32(220, 40, 40, 200);
            dl->AddRectFilled(ImVec2(vuX, vuY + vuH - barHL), ImVec2(vuX + vuW, vuY + vuH), colL);

            // Right bar
            float lvlR = std::min(it->second.vuR, 1.f);
            float barHR = lvlR * vuH;
            ImU32 colR = (lvlR < 0.85f) ? IM_COL32(40, 200, 40, 200) : IM_COL32(220, 40, 40, 200);
            dl->AddRectFilled(ImVec2(vuX + vuW + 1.f * zoom, vuY + vuH - barHR),
                              ImVec2(vuX + 2 * vuW + 1.f * zoom, vuY + vuH), colR);
        }
    }

    // Header separator line
    float sepY = pos.y + kHeaderHeight * zoom;
    dl->AddLine(ImVec2(pos.x, sepY), ImVec2(pos.x + w, sepY), borderColor, 1.f);

    // Output pin (right side of header) — green if connected, red if not
    ImVec2 outPin = outputPinPos(pos);
    bool outputConnected = connectedOutputIDs.count(nodeID) > 0;
    ImU32 outPinFill = outputConnected ? colorPinWired() : colorPinRequired();
    if (isMuted) outPinFill = withMuteAlpha(outPinFill);
    ImU32 outPinBorder = isMuted ? withMuteAlpha(colorNodeBorder()) : colorNodeBorder();
    dl->AddCircleFilled(outPin, kPinRadius * zoom, outPinFill);
    dl->AddCircle(outPin, kPinRadius * zoom, outPinBorder, 0, 1.f);

    // Input pins
    for (int i = 0; i < numSignals; i++)
    {
        ImVec2 pinPos = inputPinPos(pos, i);
        int srcID = sc->gnInput(guiIndex, i);
        bool isWired = isRealConnection(srcID, sc);

        ImU32 pinColor;
        if (isWired)
            pinColor = colorPinWired();
        else if (i < numReq)
            pinColor = colorPinRequired();
        else
            pinColor = colorPinOptional();

        ImU32 pinBorder = colorNodeBorder();
        if (isMuted)
        {
            pinColor = withMuteAlpha(pinColor);
            pinBorder = withMuteAlpha(pinBorder);
        }

        dl->AddCircleFilled(pinPos, kPinRadius * zoom, pinColor);
        dl->AddCircle(pinPos, kPinRadius * zoom, pinBorder, 0, 1.f);

        // Input label (to the right of the pin, inside the node)
        if (typeDef && i < (int)typeDef->inputs.size() && fontSize >= 6.f)
        {
            const char* label = typeDef->inputs[i].name.c_str();
            float labelX = pinPos.x + (kPinRadius + 3.f) * zoom;
            float labelY = pinPos.y - fontSize * 0.5f;
            dl->AddText(pickFont(fontSize), fontSize,
                        ImVec2(labelX, labelY), textColor, label);
        }
    }

    // Voice count on VoiceManager: in node body, vertical center, 75% to the right, 2x input font
    if (nodeType == VOICEMANAGER_ID)
    {
        auto it = liveDataCache.find(nodeID);
        if (it != liveDataCache.end() && it->second.voiceCount > 0)
        {
            char vcBuf[16];
            snprintf(vcBuf, sizeof(vcBuf), "%d", it->second.voiceCount);
            float vcFontSize = fontSize * 2.f;
            float bodyH = (float)numSignals * kRowHeight * zoom;
            float bodyCenterY = sepY + bodyH * 0.5f;
            ImVec2 vcSize = ImGui::CalcTextSize(vcBuf);
            float vcScale = vcFontSize / ImGui::GetFontSize();
            float vcX = pos.x + w * 0.75f - vcSize.x * vcScale * 0.5f;
            float vcY = bodyCenterY - vcFontSize * 0.5f;
            dl->AddText(pickFont(vcFontSize), vcFontSize, ImVec2(vcX, vcY),
                        IM_COL32(0, 0, 0, 255), vcBuf);
        }
    }

    // Edit button at bottom of node
    if (hasEditBtn)
    {
        float btnY = pos.y + (kHeaderHeight + (float)numSignals * kRowHeight) * zoom;
        float btnH = kEditButtonHeight * zoom;
        ImVec2 btnMin(pos.x, btnY);
        ImVec2 btnMax(pos.x + w, btnY + btnH);

        // Gray button-like background with slight 3D effect
        ImU32 btnBg = IM_COL32(180, 180, 180, 255);
        if (isMuted)
            btnBg = withMuteAlpha(btnBg);
        float btnInset = 2.f * zoom;
        ImVec2 btnInMin(btnMin.x + btnInset, btnMin.y + 1.f * zoom);
        ImVec2 btnInMax(btnMax.x - btnInset, btnMax.y - 1.f * zoom);
        dl->AddRectFilled(btnInMin, btnInMax, btnBg, 2.f * zoom);
        // Light top edge, dark bottom edge for 3D look
        ImU32 btnHi = isMuted ? withMuteAlpha(IM_COL32(220, 220, 220, 255)) : IM_COL32(220, 220, 220, 255);
        ImU32 btnLo = isMuted ? withMuteAlpha(IM_COL32(120, 120, 120, 255)) : IM_COL32(120, 120, 120, 255);
        dl->AddLine(ImVec2(btnInMin.x, btnInMin.y), ImVec2(btnInMax.x, btnInMin.y), btnHi, 1.f);
        dl->AddLine(ImVec2(btnInMin.x, btnInMax.y), ImVec2(btnInMax.x, btnInMax.y), btnLo, 1.f);

        // Mode text
        if (fontSize >= 6.f)
        {
            std::string modeText = buildModeText(guiIndex);
            ImVec2 textSize = ImGui::CalcTextSize(modeText.c_str());
            float textScale = fontSize / ImGui::GetFontSize();
            float textX = pos.x + (w - textSize.x * textScale) * 0.5f;
            float textY = btnY + (btnH - fontSize) * 0.5f;
            dl->AddText(pickFont(fontSize), fontSize,
                        ImVec2(textX, textY), textColor, modeText.c_str());
        }

        // Hit-test: detect click on button to open/toggle edit panel
        ImGuiIO& io = ImGui::GetIO();
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !isWireDragging && !mouseOverEditPanel && canvasHovered
                && hitTestNode(io.MousePos, canvasOrigin) == nodeID)
        {
            ImVec2 mpos = io.MousePos;
            if (mpos.x >= btnMin.x && mpos.x <= btnMax.x &&
                mpos.y >= btnMin.y && mpos.y <= btnMax.y)
            {
                {
                    auto _it = std::find(openEditPanels.begin(), openEditPanels.end(), nodeID);
                    if (_it != openEditPanels.end())
                        closeEditPanel(nodeID);
                    else
                        openEditPanels.push_back(nodeID);  // push_back = topmost (last drawn)
                    bringToFront(nodeID);
                }
            }
        }
    }

    // ── Load/Save Channel buttons (ChannelRoot only) ──
    if (hasChannelBtns)
    {
        int ch = sc->guiNode(guiIndex)->FixedChannel;
        float btnBaseY = pos.y + (kHeaderHeight + (float)numSignals * kRowHeight
                                  + (hasEditBtn ? kEditButtonHeight : 0.f)) * zoom;
        float btnH = kEditButtonHeight * zoom;

        const char* btnLabels[2] = { "Load Channel", "Save Channel" };
        for (int bi = 0; bi < 2; bi++)
        {
            float btnY = btnBaseY + bi * btnH;
            ImVec2 btnMin(pos.x, btnY);
            ImVec2 btnMax(pos.x + w, btnY + btnH);

            ImU32 btnBg = isMuted ? withMuteAlpha(IM_COL32(160, 160, 160, 255)) : IM_COL32(160, 160, 160, 255);
            float btnInset = 2.f * zoom;
            ImVec2 btnInMin(btnMin.x + btnInset, btnMin.y + 1.f * zoom);
            ImVec2 btnInMax(btnMax.x - btnInset, btnMax.y - 1.f * zoom);
            dl->AddRectFilled(btnInMin, btnInMax, btnBg, 2.f * zoom);
            ImU32 btnHi = isMuted ? withMuteAlpha(IM_COL32(200, 200, 200, 255)) : IM_COL32(200, 200, 200, 255);
            ImU32 btnLo = isMuted ? withMuteAlpha(IM_COL32(100, 100, 100, 255)) : IM_COL32(100, 100, 100, 255);
            dl->AddLine(ImVec2(btnInMin.x, btnInMin.y), ImVec2(btnInMax.x, btnInMin.y), btnHi, 1.f);
            dl->AddLine(ImVec2(btnInMin.x, btnInMax.y), ImVec2(btnInMax.x, btnInMax.y), btnLo, 1.f);

            if (fontSize >= 6.f)
            {
                ImVec2 ts = ImGui::CalcTextSize(btnLabels[bi]);
                float tscale = fontSize / ImGui::GetFontSize();
                float tx = pos.x + (w - ts.x * tscale) * 0.5f;
                float ty = btnY + (btnH - fontSize) * 0.5f;
                dl->AddText(pickFont(fontSize), fontSize, ImVec2(tx, ty), textColor, btnLabels[bi]);
            }

            // Click handling
            ImGuiIO& io = ImGui::GetIO();
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !isWireDragging && !mouseOverEditPanel && canvasHovered
                && hitTestNode(io.MousePos, canvasOrigin) == nodeID)
            {
                ImVec2 mpos = io.MousePos;
                if (mpos.x >= btnMin.x && mpos.x <= btnMax.x &&
                    mpos.y >= btnMin.y && mpos.y <= btnMax.y)
                {
                    char buf[512] = {"MyChannel.64k2Channel"};
                    bool forSave = (bi != 0);
                    bool ok = K64GUI::openFileDialog(
                        buf, (int)sizeof(buf),
                        "64klang2 Channel\0*.64k2Channel\0All Files\0*.*\0",
                        "64k2Channel", forSave);
                    if (ok)
                    {
                        if (!forSave)
                        {
                            if (sc->loadChannel(ch, std::string(buf)))
                            {
                                selectedNodeIDs.clear();
                                syncSelectionToCore();
                                sc->numGUINodes(); // rebuild _nodesGUIAccessor — loadChannel invalidated it
                                rebuildZOrder();   // new channel nodes weren't in nodeZOrder yet
                                return true;       // break draw loop, same as node deletion
                            }
                        }
                        else
                        {
                            sc->saveChannel(ch, std::string(buf));
                        }
                    }
                }
            }
        }
    }

    // ── Channel name label (ChannelRoot only): below Load/Save, centered, as wide as needed ──
    if (hasChannelBtns)
    {
        std::string channelName = sc->guiNode(guiIndex)->Name;
        if (!channelName.empty())
        {
            float labelBaseY = pos.y + (kHeaderHeight + (float)numSignals * kRowHeight
                                        + (hasEditBtn ? kEditButtonHeight : 0.f)
                                        + kEditButtonHeight * 2.f) * zoom;
            ImVec2 textSize = ImGui::CalcTextSize(channelName.c_str());
            float textScale = fontSize / ImGui::GetFontSize();
            float textW = textSize.x * textScale;
            float textH = fontSize;
            float pad = 4.f * zoom;
            float labelW = textW + pad * 2.f;
            float labelH = kRowHeight * zoom;
            // Center horizontally with node body
            float labelX = pos.x + (w - labelW) * 0.5f;
            float labelY = labelBaseY;
            ImVec2 labelMin(labelX, labelY);
            ImVec2 labelMax(labelX + labelW, labelY + labelH);
            ImU32 labelBg = isMuted ? withMuteAlpha(colorGlobalNode()) : colorGlobalNode();
            dl->AddRectFilled(labelMin, labelMax, labelBg, 2.f * zoom);
            float textX = labelX + pad;
            float textY = labelBaseY + (labelH - textH) * 0.5f;
            dl->AddText(pickFont(fontSize), fontSize, ImVec2(textX, textY), textColor, channelName.c_str());
        }
    }

    // ── "Add Input" pill (MultiAdd / NoteController only) ──
    if (hasAddInput && numSignals < 16)
    {
        // Position: immediately below all existing inputs (and edit button if any)
        float pillBaseY = pos.y + nodeHeight(numSignals, hasEditBtn, false) * zoom;
        float pillH     = kRowHeight * zoom;
        float pillInset = 8.f * zoom;
        ImVec2 pillMin(pos.x + pillInset, pillBaseY + 2.f * zoom);
        ImVec2 pillMax(pos.x + w - pillInset, pillBaseY + pillH - 2.f * zoom);

        // Highlight when a wire is being dragged toward it
        bool wireHover = isWireDragging && ImGui::IsMouseHoveringRect(pillMin, pillMax, false);
        ImU32 pillBg = wireHover
            ? IM_COL32(50, 180, 80, 200)
            : IM_COL32(40, 40, 45, 160);
        ImU32 pillBorder = wireHover
            ? IM_COL32(100, 255, 130, 255)
            : IM_COL32(120, 120, 130, 180);
        ImU32 pillText = wireHover
            ? IM_COL32(220, 255, 220, 255)
            : IM_COL32(160, 160, 170, 255);

        float pillRadius = (pillMax.y - pillMin.y) * 0.4f;
        dl->AddRectFilled(pillMin, pillMax, pillBg, pillRadius);
        dl->AddRect(pillMin, pillMax, pillBorder, pillRadius, 0, 1.f);

        if (fontSize >= 6.f)
        {
            const char* label = "+ Add Input";
            ImVec2 ts = ImGui::CalcTextSize(label);
            float tscale = fontSize / ImGui::GetFontSize();
            float tx = pillMin.x + ((pillMax.x - pillMin.x) - ts.x * tscale) * 0.5f;
            float ty = pillMin.y + ((pillMax.y - pillMin.y) - fontSize) * 0.5f;
            dl->AddText(pickFont(fontSize), fontSize, ImVec2(tx, ty), pillText, label);
        }
    }

    return false;
}

// ── Wire Drawing ─────────────────────────────────────────────────────────

void NodeCanvas::drawWires(ImDrawList* dl, const ImVec2& canvasOrigin)
{
    SynthController* sc = SynthController::instance();
    if (!sc) return;

    int numNodes = sc->numGUINodes();

    for (DWORD toNodeID : sc->activeNodeIDs())
    {
        auto* toGi = sc->guiNode(toNodeID);
        if (!toGi || !toGi->Visible)
            continue;

        int numSignals = effectiveInputCount(toNodeID);
        ImVec2 toPos = nodeScreenPos(toGi->X, toGi->Y, canvasOrigin);

        bool toSelected = selectedNodeIDs.count((int)toNodeID) > 0;

        for (int pin = 0; pin < numSignals; pin++)
        {
            int srcID = sc->gnInput(toNodeID, pin);
            if (!isRealConnection(srcID, sc))
                continue;

            auto* fromGi = sc->guiNode(srcID);
            if (!fromGi || !fromGi->Visible)
                continue;

            ImVec2 fromPos = nodeScreenPos(fromGi->X, fromGi->Y, canvasOrigin);

            ImVec2 p0 = outputPinPos(fromPos);
            ImVec2 p3 = inputPinPos(toPos, pin);
            ImVec2 p1 = ImVec2(p0.x + kWireStubLen * zoom, p0.y);
            ImVec2 p2 = ImVec2(p3.x - kWireStubLen * zoom, p3.y);

            // Wire color: context wire (insertion target) = SpringGreen, selected = gold, else by scope
            ImU32 wireColor;
            bool isContextWire = (contextWireFromID == (int)srcID && contextWireToID == (int)toNodeID && contextWirePinIndex == pin);
            if (isContextWire)
                wireColor = colorContextWire();
            else if (toSelected)
                wireColor = colorSelectedWire();
            else
            {
                bool fromGlobal = fromGi->Node->isGlobal;
                wireColor = fromGlobal ? colorGlobalWire() : colorVoiceWire();
            }

            dl->AddLine(p0, p1, wireColor, kWireThickness * zoom);
            dl->AddLine(p1, p2, wireColor, kWireThickness * zoom);
            dl->AddLine(p2, p3, wireColor, kWireThickness * zoom);
        }
    }
}

// ── Render ───────────────────────────────────────────────────────────────

void NodeCanvas::render()
{
    ImVec2 canvasPos = ImGui::GetCursorScreenPos();
    ImVec2 canvasSize = ImGui::GetContentRegionAvail();
    canvasSizeCache = canvasSize;

    // Create an invisible button covering the canvas area to capture input
    ImGui::InvisibleButton("##canvas", canvasSize,
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    canvasHovered = ImGui::IsItemHovered();

    // Suppress canvas interaction while any popup (combo dropdown, context menu, …) is open.
    // Without this, the click that dismisses the popup also hits the canvas.
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
        canvasHovered = false;

    SynthController* sc = SynthController::instance();

    // Patch-load reset: if node count changed drastically, reset view.
    // Small changes (±1..2 nodes) are normal add/delete — only update the count.
    if (sc && sc->isInitialized())
    {
        int currentCount = sc->numGUINodes();
        if (currentCount != lastNodeCount)
        {
            // Only do a full reset when transitioning from 0 nodes (actual patch load).
            // For ordinary add/delete — even bulk paste/delete — do NOT clear edit panels;
            // the stale-node cleanup in drawEditPanel handles any panels whose node was deleted.
            if (lastNodeCount == 0)
            {
                selectedNodeIDs.clear();
                mutedNodeIDs.clear();
                isDragging = false;
                pressedNodeID = -1;
                isRubberBanding = false;
                isWireDragging = false;
                wireDragFromNodeID = -1;
                wireDragInsertMode = false;
                showContextMenu = false;
                openEditPanels.clear();
                paramSyncState.clear();
                nodeZOrder.clear();
                syncSelectionToCore();
            }
            lastNodeCount = currentCount;
        }

        // Rebuild Z-order if empty (first frame after patch load, or first boot).
        if (nodeZOrder.empty() && sc->numGUINodes() > 0)
            rebuildZOrder();

        // Center view on the node graph (nodes are placed around 16384,16384)
        if (needsInitialView && canvasSize.x > 0 && canvasSize.y > 0)
        {
            needsInitialView = false;
            zoom = 0.25f;
            // offset such that canvas center (16384,16384) maps to screen center
            // screenPos = canvasOrigin + (nodeCoord + offset) * zoom
            // We want screen center = canvasOrigin + canvasSize/2
            // So: canvasSize/2 = (16384 + offset) * zoom
            // => offset = canvasSize / (2 * zoom) - 16384
            offsetX = canvasSize.x / (2.f * zoom) - 16384.f;
            offsetY = canvasSize.y / (2.f * zoom) - 16384.f;
        }
    }

    updateMouseOverEditPanel(canvasPos);

    handleMinimapInput(canvasPos, canvasSize);
    handlePanZoom(canvasPos, canvasSize);
    handleNodeInteraction(canvasPos, canvasSize);

    ImDrawList* dl = ImGui::GetWindowDrawList();

    // Clip to canvas area
    dl->PushClipRect(canvasPos, ImVec2(canvasPos.x + canvasSize.x, canvasPos.y + canvasSize.y), true);

    // Draw background grid
    float gridStep = kCanvasGridStep * zoom;
    if (gridStep > 5.f)
    {
        ImU32 gridColor = IM_COL32(50, 50, 55, 100);
        float gridOffX = fmodf(offsetX * zoom, gridStep);
        float gridOffY = fmodf(offsetY * zoom, gridStep);
        for (float x = gridOffX; x < canvasSize.x; x += gridStep)
            dl->AddLine(ImVec2(canvasPos.x + x, canvasPos.y),
                        ImVec2(canvasPos.x + x, canvasPos.y + canvasSize.y), gridColor);
        for (float y = gridOffY; y < canvasSize.y; y += gridStep)
            dl->AddLine(ImVec2(canvasPos.x, canvasPos.y + y),
                        ImVec2(canvasPos.x + canvasSize.x, canvasPos.y + y), gridColor);
    }

    if (sc && sc->isInitialized())
    {
        // Live signal readback
        for (DWORD nid : sc->activeNodeIDs())
        {
            auto* gi = sc->guiNode(nid);
            if (!gi || !gi->Visible)
                continue;
            int nodeType = gi->Node->id;

            if (nodeType == SYNTHROOT_ID || nodeType == CHANNELROOT_ID)
            {
                auto& ld = liveDataCache[(int)nid];
                float newL = (float)std::abs(sc->getNodeSignal(nid, 0, -2));
                float newR = (float)std::abs(sc->getNodeSignal(nid, 1, -2));
                ld.vuL = std::max(ld.vuL * 0.95f, newL);
                ld.vuR = std::max(ld.vuR * 0.95f, newR);
                if (nodeType == CHANNELROOT_ID)
                    ld.channelActive = sc->getChannelActive(nid);
            }
            else if (nodeType == VOICEMANAGER_ID)
            {
                liveDataCache[(int)nid].voiceCount = sc->getNumActiveVoices(nid);
            }
        }

        // Build set of nodes whose output is connected (for output pin coloring)
        connectedOutputIDs.clear();
        {
            for (DWORD nodeID : sc->activeNodeIDs())
            {
                if (!sc->guiNode(nodeID)->Visible) continue;
                int nSig = effectiveInputCount(nodeID);
                for (int p = 0; p < nSig; p++)
                {
                    int srcID = sc->gnInput(nodeID, p);
                    if (isRealConnection(srcID, sc))
                        connectedOutputIDs.insert(srcID);
                }
            }
        }

        // Draw wires first (behind nodes)
        drawWires(dl, canvasPos);

        // Draw ghost wire during wire drag
        drawGhostWire(dl, canvasPos);

        // Draw nodes in Z-order (back-to-front, back = first drawn = behind)
        for (int zid : nodeZOrder)
        {
            if (!sc->guiNode(zid) || !sc->guiNode(zid)->Visible) continue;
            if (drawNode(dl, zid, canvasPos))
                break;
        }

        // Draw rubber-band overlay on top
        drawRubberBand(dl);
    }
    else
    {
        // No patch loaded — show placeholder
        const char* msg = "No patch loaded";
        ImVec2 textSize = ImGui::CalcTextSize(msg);
        dl->AddText(ImVec2(canvasPos.x + (canvasSize.x - textSize.x) * 0.5f,
                           canvasPos.y + (canvasSize.y - textSize.y) * 0.5f),
                    IM_COL32(180, 180, 180, 255), msg);
    }

    // Show debug overlay
    if (showDebugOverlay)
    {
        ImGuiIO& io = ImGui::GetIO();

        // Frame counter + FPS
        debugFrameCount++;

        SynthController* sc2 = SynthController::instance();
        bool winHovered = ImGui::IsWindowHovered();
        int hitID = -1;
        int numNodes2 = 0;
        if (sc2 && sc2->isInitialized())
        {
            numNodes2 = sc2->numGUINodes();
            hitID = hitTestNode(io.MousePos, canvasPos);
        }
        // Canvas-projected mouse position: inverse of nodeScreenPos
        float canvasMouseX = (io.MousePos.x - canvasPos.x) / zoom - offsetX;
        float canvasMouseY = (io.MousePos.y - canvasPos.y) / zoom - offsetY;

        char dbg[7][256] = {};
        snprintf(dbg[0], sizeof(dbg[0]), "64klang3  %s", K64_VERSION_FULL);
        snprintf(dbg[1], sizeof(dbg[1]),
                    "Frame=%-8llu  FPS=%.1f  dt=%.3fms",
                    (unsigned long long)debugFrameCount, io.Framerate, io.DeltaTime * 1000.f);
        snprintf(dbg[2], sizeof(dbg[2]),
                    "Mouse=%.1f,%.1f  CanvasOrigin=%.1f,%.1f  DisplaySize=%.0fx%.0f",
                    io.MousePos.x, io.MousePos.y,
                    canvasPos.x, canvasPos.y,
                    io.DisplaySize.x, io.DisplaySize.y);
        snprintf(dbg[3], sizeof(dbg[3]),
                    "CanvasXY=%.1f,%.1f  Zoom=%.3f  Offset=%.1f,%.1f",
                    canvasMouseX, canvasMouseY,
                    zoom, offsetX, offsetY);
        snprintf(dbg[4], sizeof(dbg[4]),
                    "ItemHov=%d WinHov=%d MB0=%d MB1=%d  Hit=%d Sel=%d Nodes=%d",
                    (int)canvasHovered, (int)winHovered,
                    (int)io.MouseDown[0], (int)io.MouseDown[1],
                    hitID, (int)selectedNodeIDs.size(), numNodes2);

        float lineH = ImGui::CalcTextSize("X").y + 2.f;
        float maxW = 0;
        for (auto& line : dbg)
            maxW = std::max(maxW, ImGui::CalcTextSize(line).x);
        ImVec2 dbgPos(canvasPos.x + 4, canvasPos.y + 4);
        dl->AddRectFilled(dbgPos,
                            ImVec2(dbgPos.x + maxW + 8, dbgPos.y + lineH * 7 + 6),
                            IM_COL32(0, 0, 0, 200));
        for (int li = 0; li < 7; li++)
            dl->AddText(ImVec2(dbgPos.x + 4, dbgPos.y + 3 + li * lineH),
                        IM_COL32(255, 255, 0, 255), dbg[li]);
    }

    // Draw edit panels (world-space, inside clip rect)
    drawEditPanel(dl, canvasPos);

    dl->PopClipRect();

    drawMinimap(canvasPos, canvasSize);

    // Version label — top-left corner of the canvas (same position as debug overlay)
    {
        ImVec2 vpos(canvasPos.x + 4.f, canvasPos.y + 4.f);
        dl->AddText(vpos, IM_COL32(200, 50, 50, 200), K64_VERSION_FULL);
    }

    if (ImGui::BeginPopupModal("Rename node", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        if (ImGui::IsWindowAppearing())
            ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(18.f * ImGui::GetFontSize());
        bool apply = ImGui::InputTextWithHint("##name", "Leave blank to reset", &renameText,
                                              ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::Button("Rename") || apply)
        {
            sc->setName(renameNodeID, renameText);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    // Context menu popup (must be outside clip rect)
    if (showContextMenu)
    {
        // Position at cursor; flip upward when near screen bottom so menu
        // doesn't get clipped.  ImGui will finalize the size on first frame,
        // so we use a pivot: (0,0) = top-left at cursor, (0,1) = bottom-left.
        {
            ImVec2 cursor = ImGui::GetIO().MousePos;
            float  screenH = ImGui::GetIO().DisplaySize.y;
            // Estimate: a typical node menu is ~400px tall; if less than that
            // remains below the cursor, anchor the bottom of the menu there.
            float pivotY = (screenH - cursor.y < 400.f) ? 1.f : 0.f;
            ImGui::SetNextWindowPos(cursor, ImGuiCond_Appearing, ImVec2(0.f, pivotY));
        }
        if (ImGui::BeginPopup("##nodeMenu"))
        {
            const float menuFontScale = 18.f / ImGui::GetFont()->FontSize;
            ImGui::SetWindowFontScale(menuFontScale);

            // "Stop wiring" entry — only shown during continuous wire mode
            if (wireDragInsertMode)
            {
                if (ImGui::MenuItem("Stop wiring"))
                {
                    wireDragInsertMode = false;
                    isWireDragging = false;
                    wireDragFromNodeID = -1;
                    ImGui::CloseCurrentPopup();
                    showContextMenu = false;
                }
                ImGui::Separator();
            }

            // Paste entries — only on background context menu (not wire insert, not wire right-click)
            if (!wireDragInsertMode && contextWireFromID == -1 && contextWireToID == -1 &&
                !clipboard.empty())
            {
                if (ImGui::MenuItem("Paste selection"))
                {
                    pasteNodes(false, false);
                    ImGui::CloseCurrentPopup();
                    showContextMenu = false;
                }
                if (ImGui::MenuItem("Paste as Voice"))
                {
                    pasteNodes(false, true);
                    ImGui::CloseCurrentPopup();
                    showContextMenu = false;
                }
                if (ImGui::MenuItem("Paste as Global"))
                {
                    pasteNodes(true, false);
                    ImGui::CloseCurrentPopup();
                    showContextMenu = false;
                }
                ImGui::Separator();
            }

            // Signal Visualizer — wire right-click shortcut (inserts on the wire)
            if (!wireDragInsertMode && contextWireFromID >= 0 && contextWireToID >= 0 && contextWirePinIndex >= 0)
            {
                if (ImGui::MenuItem("Signal Visualizer"))
                {
                    int channel = -2;
                    bool isGlobal = false;
                    if (sc)
                    {
                        int refID = contextWireFromID >= 0 ? contextWireFromID
                                  : (!selectedNodeIDs.empty() ? *selectedNodeIDs.begin() : -1);
                        if (refID >= 0)
                        {
                            int gi2 = refID;
                            if (gi2 >= 0)
                            {
                                channel  = sc->guiNode(gi2)->FixedChannel;
                                isGlobal = sc->guiNode(gi2)->Node->isGlobal;
                            }
                        }
                        bool doInsert = (contextWireFromID >= 0 && contextWireToID >= 0 &&
                                         contextWirePinIndex >= 0);
                        if (doInsert)
                        {
                            int fromGI2 = contextWireFromID;
                            int toGI2   = contextWireToID;
                            if (fromGI2 < 0 || toGI2 < 0)
                                doInsert = false;
                            else
                            {
                                int fromType = sc->guiNode(fromGI2)->Node->id;
                                int toType   = sc->guiNode(toGI2)->Node->id;
                                bool forbidden = (fromType == (int)VOICEROOT_ID && toType == (int)VOICEMANAGER_ID) ||
                                                 (fromType == (int)VOICEMANAGER_ID && toType == (int)NOTECONTROLLER_ID);
                                if (forbidden)
                                    doInsert = false;
                            }
                        }
                        sc->killVoices();
                        ImVec2 createPos = snapToGrid ? snapWorldPosToGrid(contextMenuCanvasPos) : contextMenuCanvasPos;
                        SynthNode* newNode = sc->createGUINode((DWORD)SIGNAL_VISUALIZER_ID,
                                                               (DWORD)channel,
                                                               (DWORD)(isGlobal ? 1 : 0),
                                                               createPos.x,
                                                               createPos.y);
                        if (newNode)
                        {
                            int newID = (int)newNode->valueOffset;
                            bringToFront(newID);
                            if (doInsert)
                            {
                                sc->disconnectInput((DWORD)contextWireToID, (DWORD)contextWirePinIndex);
                                sc->connectInput((DWORD)contextWireFromID, (DWORD)newID, 0);
                                sc->connectInput((DWORD)newID, (DWORD)contextWireToID, (DWORD)contextWirePinIndex);
                            }
                        }
                        contextWireFromID = -1;
                        contextWireToID = -1;
                        contextWirePinIndex = -1;
                        sc->numGUINodes();
                    }
                    ImGui::CloseCurrentPopup();
                    showContextMenu = false;
                }
                ImGui::Separator();
            }

            const auto& cats = NodeConfig::instance().getCategories();
            for (const auto& cat : cats)
            {
                // Set submenu position with a pivot BEFORE BeginMenu.
                // ImGui's internal BeginMenu calls SetNextWindowPos without a pivot, so the
                // window_pos_with_pivot branch (which runs first in Begin) will use our value.
                // Use pivot (0,1) = bottom-left anchor when the item is in the lower half of
                // the screen so the menu opens upward; (0,0) = top-left otherwise.
                {
                    float screenH  = ImGui::GetIO().DisplaySize.y;
                    ImVec2 itemPos = ImGui::GetCursorScreenPos();
                    float  pivotY  = (itemPos.y > screenH * 0.5f) ? 1.0f : 0.0f;
                    ImGui::SetNextWindowPos(itemPos, ImGuiCond_Always, ImVec2(0.0f, pivotY));
                }
                const auto& nodes = NodeConfig::instance().getNodesInCategory(cat);
                if (ImGui::BeginMenu(cat.c_str()))
                {
                    for (const auto* nodeDef : nodes)
                    {
                        if (ImGui::MenuItem(nodeDef->name.c_str()))
                        {
                            int channel = -2;
                            bool isGlobal = false;
                            bool doWireDragInsert = wireDragInsertMode && wireDragFromNodeID >= 0;
                            bool ctrlHeld = isCtrlHeld();
                            if (ctrlHeld)
                            {
                                // Ctrl: explicitly create global node (same for wire-drag and regular menu)
                                isGlobal = true;
                                channel = -2;
                            }
                            else if (doWireDragInsert)
                            {
                                // Continuous wiring: default to voice (no derivation from wire source)
                                isGlobal = false;
                                channel = -2;
                            }
                            else if (sc)
                            {
                                // Regular menu: derive from context wire or selection
                                int refID = contextWireFromID >= 0 ? contextWireFromID
                                          : (!selectedNodeIDs.empty() ? *selectedNodeIDs.begin() : -1);
                                if (refID >= 0)
                                {
                                    int gi = refID;
                                    if (gi >= 0)
                                    {
                                        channel = sc->guiNode(gi)->FixedChannel;
                                        isGlobal = sc->guiNode(gi)->Node->isGlobal;
                                    }
                                }
                                // else defaults: voice, channel -2
                            }
                            // Voice type inputs (id > CONSTANT_ID) can never be global; ignore Ctrl
                            if ((int)nodeDef->id > (int)CONSTANT_ID)
                                isGlobal = false;
                            // Wire insertion: context wire set + node allows insertion
                            bool doInsert = (contextWireFromID >= 0 && contextWireToID >= 0 &&
                                            contextWirePinIndex >= 0 && nodeDef->allowSignalInsertion);
                            if (doInsert)
                            {
                                int fromGI = contextWireFromID;
                                int toGI = contextWireToID;
                                if (fromGI >= 0 && toGI >= 0)
                                {
                                    int fromType = sc->guiNode(fromGI)->Node->id;
                                    int toType = sc->guiNode(toGI)->Node->id;
                                    // Don't insert on VoiceRoot→VoiceManager or VoiceManager→NoteController
                                    bool forbidden = (fromType == (int)VOICEROOT_ID && toType == (int)VOICEMANAGER_ID) ||
                                                    (fromType == (int)VOICEMANAGER_ID && toType == (int)NOTECONTROLLER_ID);
                                    if (forbidden)
                                        doInsert = false;
                                }
                                else
                                    doInsert = false;
                            }
                            if (sc)
                            {
                                // Continuous wiring: prevent voice→global (same rule as pin connection)
                                bool blockWireDragInsert = false;
                                if (doWireDragInsert && isGlobal)
                                {
                                    int fromGI = wireDragFromNodeID;
                                    if (fromGI >= 0 && !sc->guiNode(fromGI)->Node->isGlobal)
                                    {
                                        int fromType = sc->guiNode(fromGI)->Node->id;
                                        // VoiceRoot→VoiceManager is allowed; other voice→global is not
                                        if (fromType != (int)VOICEROOT_ID)
                                        {
                                            showToast("A voice node output cannot be connected to a global node input!");
                                            blockWireDragInsert = true;
                                            wireDragInsertMode = false;  // stay in wire drag, user can pick a voice node
                                        }
                                    }
                                }
                                if (!blockWireDragInsert)
                                {
                                    sc->killVoices();
                                    ImVec2 createPos = doWireDragInsert ? wireDragInsertCanvasPos : contextMenuCanvasPos;
                                    if (snapToGrid)
                                        createPos = snapWorldPosToGrid(createPos);
                                    SynthNode* newNode = sc->createGUINode((DWORD)nodeDef->id, (DWORD)channel,
                                                                           (DWORD)(isGlobal ? 1 : 0),
                                                                           createPos.x, createPos.y);
                                    if (newNode)
                                        bringToFront((int)newNode->valueOffset);
                                    if (doWireDragInsert && newNode)
                                    {
                                        int newID = (int)newNode->valueOffset;
                                        sc->connectInput((DWORD)wireDragFromNodeID, (DWORD)newID, 0);
                                        wireDragFromNodeID = newID;
                                        wireDragCurrentPos = ImGui::GetIO().MousePos;
                                        wireDragInsertMode = false;
                                    }
                                    else if (doInsert && newNode)
                                {
                                    int newID = (int)newNode->valueOffset;
                                    sc->disconnectInput((DWORD)contextWireToID, (DWORD)contextWirePinIndex);
                                    sc->connectInput((DWORD)contextWireFromID, (DWORD)newID, 0);
                                    // Variable-input targets ignore index and append
                                    sc->connectInput((DWORD)newID, (DWORD)contextWireToID, (DWORD)contextWirePinIndex);
                                }
                                if (!doWireDragInsert)
                                {
                                    contextWireFromID = -1;
                                    contextWireToID = -1;
                                    contextWirePinIndex = -1;
                                    wireDragInsertMode = false;
                                }
                                }
                                sc->numGUINodes();
                            }
                        }
                    }
                    ImGui::EndMenu();
                }
            }
            ImGui::EndPopup();
        }
        else
        {
            showContextMenu = false;
            contextWireFromID = -1;
            contextWireToID = -1;
            contextWirePinIndex = -1;
            if (wireDragInsertMode)
            {
                wireDragInsertMode = false;
                isWireDragging = false;
                wireDragFromNodeID = -1;
            }
        }
    }

    // Draw toast notifications (screen-centered, on top of everything)
    drawToasts(canvasPos, canvasSize);

    // Wave File References dialog (Ctrl+W)
    drawWaveFileDialog();
}

// ── Wave File References Dialog ───────────────────────────────────────────

void NodeCanvas::drawWaveFileDialog()
{
    if (!showWaveFileDialog)
        return;

    SynthController* sc = SynthController::instance();
    if (!sc || !sc->isInitialized())
    {
        showWaveFileDialog = false;
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(600.f, 520.f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Wave File References (Ctrl+W to close)", &showWaveFileDialog))
    {
        ImGui::End();
        return;
    }

    static const char* kRateNames[] = { "11 kHz", "22 kHz", "44 kHz" };

    ImGuiTableFlags tableFlags = ImGuiTableFlags_BordersInnerV
                               | ImGuiTableFlags_ScrollY
                               | ImGuiTableFlags_RowBg
                               | ImGuiTableFlags_SizingFixedFit;

    if (ImGui::BeginTable("##wftable", 5, tableFlags))
    {
        ImGui::TableSetupScrollFreeze(0, 1); // freeze header row

        ImGui::TableSetupColumn("#",     ImGuiTableColumnFlags_WidthFixed,   30.f);
        ImGui::TableSetupColumn("File",  ImGuiTableColumnFlags_WidthStretch, 0.f);
        ImGui::TableSetupColumn("Bytes", ImGuiTableColumnFlags_WidthFixed,   80.f);
        ImGui::TableSetupColumn("Rate",  ImGuiTableColumnFlags_WidthFixed,   72.f);
        ImGui::TableSetupColumn("",      ImGuiTableColumnFlags_WidthFixed,  104.f);
        ImGui::TableHeadersRow();

        for (int i = 0; i < 32; i++)
        {
            ImGui::PushID(i);
            ImGui::TableNextRow();

            // ── Column 0: slot number (1-based) ──
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%d", i + 1);

            // ── Column 1: filename (basename only, tooltip = full path) ──
            ImGui::TableSetColumnIndex(1);
            std::string fullPath = sc->getWaveFileName(i);
            std::string displayName = "-";
            if (!fullPath.empty())
            {
                size_t slash = fullPath.find_last_of("/\\");
                displayName = (slash != std::string::npos) ? fullPath.substr(slash + 1) : fullPath;
            }
            ImGui::TextUnformatted(displayName.c_str());
            if (!fullPath.empty() && ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", fullPath.c_str());

            // ── Column 2: compressed size ──
            ImGui::TableSetColumnIndex(2);
            int compSize = sc->getWaveFileCompressedSize(i);
            if (compSize > 0)
                ImGui::Text("%d", compSize);
            else
                ImGui::TextUnformatted("-");

            // ── Column 3: sample rate combo ──
            ImGui::TableSetColumnIndex(3);
            int freq = sc->getWaveFileFrequency(i);
            if (freq < 0 || freq > 2) freq = 2;
            ImGui::SetNextItemWidth(-1.f);
            if (ImGui::Combo("##rate", &freq, kRateNames, 3) && !fullPath.empty())
                sc->setWaveFileReference(i, 0, freq, fullPath);

            // ── Column 4: Load / Clear ──
            ImGui::TableSetColumnIndex(4);
            if (ImGui::Button("Load", ImVec2(48.f, 0.f)))
            {
                char filenameBuf[512] = {};
                bool wavOk = K64GUI::openFileDialog(
                    filenameBuf, (int)sizeof(filenameBuf),
                    "Wave Files\0*.wav\0All Files\0*.*\0",
                    "wav", false);
                if (wavOk)
                    sc->setWaveFileReference(i, 0, freq, std::string(filenameBuf));
            }
            ImGui::SameLine(0.f, 4.f);
            if (ImGui::Button("Clear", ImVec2(48.f, 0.f)))
                sc->setWaveFileReference(i, 0, 0, "");

            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    ImGui::End();
}

// ─────────────────────────────────────────────────────────────────────────────

void NodeCanvas::showToast(const char* msg)
{
    double now = ImGui::GetTime();
    // Replace any existing toast with the same message (avoid stacking duplicates)
    for (auto& t : toasts)
        if (t.message == msg) { t.expireTime = now + 3.0; return; }
    toasts.push_back({ msg, now + 3.0 });
}

// ── Minimap ───────────────────────────────────────────────────────────────

// Called early in render() to compute minimap bounds, handle input, and
// clear canvasHovered when the mouse is over the minimap panel.
void NodeCanvas::handleMinimapInput(const ImVec2& canvasPos, const ImVec2& canvasSize)
{
    // Release drag on mouse-up (checked before any new click detection).
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
        minimapDragging = false;

    SynthController* sc = SynthController::instance();
    if (!sc || !sc->isInitialized()) return;

    int nNodes = sc->numGUINodes();
    if (nNodes == 0) return;

    // Compute bounding box of all visible nodes in world space.
    float gMinX =  FLT_MAX, gMinY =  FLT_MAX;
    float gMaxX = -FLT_MAX, gMaxY = -FLT_MAX;
    for (DWORD nodeID : sc->activeNodeIDs())
    {
        auto* gi = sc->guiNode(nodeID);
        if (!gi || !gi->Visible) continue;
        float nx = (float)gi->X;
        float ny = (float)gi->Y;
        float nh = nodeHeight(effectiveInputCount(nodeID), nodeHasEditButton(nodeID));
        gMinX = std::min(gMinX, nx);
        gMinY = std::min(gMinY, ny);
        gMaxX = std::max(gMaxX, nx + kNodeWidth);
        gMaxY = std::max(gMaxY, ny + nh);
    }
    if (gMinX == FLT_MAX) return;

    // Add padding around the graph bounds.
    const float pad = 300.f;
    gMinX -= pad;  gMinY -= pad;
    gMaxX += pad;  gMaxY += pad;
    float gW = gMaxX - gMinX;
    float gH = gMaxY - gMinY;
    if (gW <= 0.f || gH <= 0.f) return;

    // Minimap panel: maintain graph aspect ratio, capped at 220×160 px.
    const float mmMargin = 10.f;
    const float mmMaxW   = 220.f;
    const float mmMaxH   = 160.f;
    float aspect = gW / gH;
    float mmW, mmH;
    if (aspect > mmMaxW / mmMaxH) { mmW = mmMaxW; mmH = mmMaxW / aspect; }
    else                          { mmH = mmMaxH; mmW = mmMaxH * aspect; }
    mmW = std::max(mmW, 80.f);
    mmH = std::max(mmH, 60.f);

    ImVec2 mmMin(canvasPos.x + canvasSize.x - mmW - mmMargin,
                 canvasPos.y + canvasSize.y - mmH - mmMargin);
    ImVec2 mmMax(mmMin.x + mmW, mmMin.y + mmH);

    minimapData.panelMin  = mmMin;
    minimapData.panelMax  = mmMax;
    minimapData.graphMinX = gMinX;
    minimapData.graphMinY = gMinY;
    minimapData.graphW    = gW;
    minimapData.graphH    = gH;

    // Click / drag on minimap → pan the main viewport.
    ImGuiIO& io = ImGui::GetIO();
    bool mouseInMM = (io.MousePos.x >= mmMin.x && io.MousePos.x <= mmMax.x &&
                      io.MousePos.y >= mmMin.y && io.MousePos.y <= mmMax.y);

    if (mouseInMM && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        minimapDragging = true;

    if (minimapDragging && ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        float wx = gMinX + (io.MousePos.x - mmMin.x) / mmW * gW;
        float wy = gMinY + (io.MousePos.y - mmMin.y) / mmH * gH;
        offsetX = canvasSize.x / (2.f * zoom) - wx;
        offsetY = canvasSize.y / (2.f * zoom) - wy;
    }

    // Suppress normal canvas interaction while hovering or dragging the minimap.
    if (mouseInMM || minimapDragging)
        canvasHovered = false;
}

// Called after the canvas clip rect is popped, draws the minimap overlay.
void NodeCanvas::drawMinimap(const ImVec2& canvasPos, const ImVec2& canvasSize)
{
    SynthController* sc = SynthController::instance();
    if (!sc || !sc->isInitialized()) return;

    const ImVec2& mmMin = minimapData.panelMin;
    const ImVec2& mmMax = minimapData.panelMax;
    float gMinX = minimapData.graphMinX;
    float gMinY = minimapData.graphMinY;
    float gW    = minimapData.graphW;
    float gH    = minimapData.graphH;
    float mmW   = mmMax.x - mmMin.x;
    float mmH   = mmMax.y - mmMin.y;

    // World → minimap screen coords.
    auto worldToMM = [&](float wx, float wy) -> ImVec2 {
        return ImVec2(mmMin.x + (wx - gMinX) / gW * mmW,
                      mmMin.y + (wy - gMinY) / gH * mmH);
    };

    ImDrawList* dl = ImGui::GetForegroundDrawList();

    // Panel background and border.
    dl->AddRectFilled(mmMin, mmMax, IM_COL32(18, 20, 25, 220), 4.f);
    dl->AddRect(mmMin, mmMax, IM_COL32(70, 75, 85, 255), 4.f, 0, 1.5f);

    // Draw wires and nodes, clipped to the panel.
    dl->PushClipRect(mmMin, mmMax, true);

    // Draw wires first (behind nodes).
    for (DWORD toNodeID : sc->activeNodeIDs())
    {
        auto* toGi = sc->guiNode(toNodeID);
        if (!toGi || !toGi->Visible) continue;
        int numSig = effectiveInputCount(toNodeID);
        float toNX = (float)toGi->X;
        float toNY = (float)toGi->Y;
        float toNH = nodeHeight(numSig, nodeHasEditButton(toNodeID));
        ImVec2 toPt = worldToMM(toNX, toNY + toNH * 0.5f);

        for (int pin = 0; pin < numSig; pin++)
        {
            int srcID = sc->gnInput(toNodeID, pin);
            if (!isRealConnection(srcID, sc)) continue;
            auto* fromGi = sc->guiNode(srcID);
            if (!fromGi || !fromGi->Visible) continue;

            float fromNX = (float)fromGi->X;
            float fromNY = (float)fromGi->Y;
            float fromNH = nodeHeight(effectiveInputCount(srcID), nodeHasEditButton(srcID));
            ImVec2 fromPt = worldToMM(fromNX + kNodeWidth, fromNY + fromNH * 0.5f);

            bool isGlobal = fromGi->Node->isGlobal;
            ImU32 wireCol = isGlobal ? IM_COL32(255, 20, 147, 120)
                                     : IM_COL32(135, 206, 250, 100);
            dl->AddLine(fromPt, toPt, wireCol, 1.f);
        }
    }

    // Draw nodes on top of wires.
    for (DWORD nodeID : sc->activeNodeIDs())
    {
        auto* gi = sc->guiNode(nodeID);
        if (!gi || !gi->Visible) continue;
        float nx = (float)gi->X;
        float ny = (float)gi->Y;
        float nh = nodeHeight(effectiveInputCount(nodeID), nodeHasEditButton(nodeID));

        ImVec2 rMin = worldToMM(nx, ny);
        ImVec2 rMax = worldToMM(nx + kNodeWidth, ny + nh);
        if (rMax.x < rMin.x + 2.f) rMax.x = rMin.x + 2.f;
        if (rMax.y < rMin.y + 2.f) rMax.y = rMin.y + 2.f;

        bool isGlobal = gi->Node->isGlobal;
        bool isSel    = selectedNodeIDs.count((int)nodeID) > 0;
        ImU32 col = isSel      ? colorSelectedNode()
                  : isGlobal   ? colorGlobalNode()
                               : colorVoiceNode();
        dl->AddRectFilled(rMin, rMax, col);
    }
    dl->PopClipRect();

    // Viewport rectangle (white border + subtle fill).
    float viewMinX = -offsetX;
    float viewMinY = -offsetY;
    float viewMaxX = -offsetX + canvasSize.x / zoom;
    float viewMaxY = -offsetY + canvasSize.y / zoom;
    ImVec2 vpMin = worldToMM(viewMinX, viewMinY);
    ImVec2 vpMax = worldToMM(viewMaxX, viewMaxY);
    // Clamp to the panel boundary.
    ImVec2 vpMinC(std::max(vpMin.x, mmMin.x), std::max(vpMin.y, mmMin.y));
    ImVec2 vpMaxC(std::min(vpMax.x, mmMax.x), std::min(vpMax.y, mmMax.y));
    if (vpMaxC.x > vpMinC.x && vpMaxC.y > vpMinC.y)
    {
        dl->AddRectFilled(vpMinC, vpMaxC, IM_COL32(255, 255, 255, 28));
        dl->AddRect(vpMinC, vpMaxC, IM_COL32(255, 255, 255, 200), 0.f, 0, 1.5f);
    }
}

void NodeCanvas::drawToasts(const ImVec2& canvasPos, const ImVec2& canvasSize)
{
    double now = ImGui::GetTime();
    toasts.erase(std::remove_if(toasts.begin(), toasts.end(),
        [now](const Toast& t) { return now >= t.expireTime; }), toasts.end());
    if (toasts.empty())
        return;

    const float fontSz  = 18.f;
    const float padX    = 20.f;
    const float padY    = 9.f;
    const float rowGap  = 6.f;
    const float radius  = 5.f;

    // Measure all toasts and compute total block height
    float totalH = 0.f;
    for (const auto& t : toasts)
        totalH += fontSz + padY * 2.f + rowGap;
    totalH -= rowGap;

    // Center of the canvas in screen space
    float cx = canvasPos.x + canvasSize.x * 0.5f;
    float cy = canvasPos.y + canvasSize.y * 0.5f;
    float curY = cy - totalH * 0.5f;

    ImDrawList* dl = ImGui::GetForegroundDrawList();

    for (const auto& t : toasts)
    {
        // Fade out over the last 0.5 s
        double remaining = t.expireTime - now;
        float alpha = (float)std::min(1.0, remaining * 2.0);
        unsigned int a8  = (unsigned int)(alpha * 210);
        unsigned int ta8 = (unsigned int)(alpha * 255);

        float tw = ImGui::GetFont()->CalcTextSizeA(fontSz, FLT_MAX, 0.f,
                       t.message.c_str()).x;
        float rw = tw + padX * 2.f;
        float rh = fontSz + padY * 2.f;
        float rx = cx - rw * 0.5f;

        dl->AddRectFilled(ImVec2(rx, curY), ImVec2(rx + rw, curY + rh),
                          IM_COL32(18, 18, 22, a8), radius);
        dl->AddRect(ImVec2(rx, curY), ImVec2(rx + rw, curY + rh),
                    IM_COL32(200, 70, 70, ta8), radius, 0, 1.5f);
        dl->AddText(pickFont(fontSz), fontSz,
                    ImVec2(rx + padX, curY + padY),
                    IM_COL32(255, 230, 230, ta8), t.message.c_str());

        curY += rh + rowGap;
    }
}

} // namespace K64GUI
