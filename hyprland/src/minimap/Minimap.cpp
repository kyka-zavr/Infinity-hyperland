// Copyright (c) 2026, kyka-zavr.

#include "Minimap.hpp"

#include "../Compositor.hpp"
#include "../config/ConfigValue.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../layout/algorithm/Algorithm.hpp"
#include "../layout/algorithm/floating/infinity/InfinityCanvas.hpp"
#include "../layout/space/Space.hpp"
#include "../output/Monitor.hpp"
#include "../render/Renderer.hpp"
#include "../render/pass/RectPassElement.hpp"
#include "../state/MonitorState.hpp"
#include "../workspace/HLWorkspace.hpp"

#include <algorithm>

using namespace Minimap;

static CBox unite(const CBox& a, const CBox& b) {
    const double X0 = std::min(a.x, b.x);
    const double Y0 = std::min(a.y, b.y);
    const double X1 = std::max(a.x + a.w, b.x + b.w);
    const double Y1 = std::max(a.y + a.h, b.y + b.h);
    return CBox{X0, Y0, X1 - X0, Y1 - Y0};
}

// logical pixels, multiplied by the monitor scale when drawn
static constexpr double MAP_W  = 220.0;
static constexpr double MAP_H  = 140.0;
static constexpr double MARGIN = 16.0;

UP<CMinimap>& Minimap::minimap() {
    static UP<CMinimap> p = makeUnique<CMinimap>();
    return p;
}

void CMinimap::draw(Render::CRenderContext& ctx, PHLMONITOR monitor) {
    static auto PENABLED = CConfigValue<Config::BOOL>("infinity:minimap");
    if (!monitor || !*PENABLED)
        return;

    if (monitor != Desktop::focusState()->monitor())
        return;

    const auto WS = monitor->m_activeWorkspace;
    if (!WS || !WS->space() || !WS->space()->algorithm() || !WS->space()->algorithm()->infinityActive())
        return;

    // the page the monitor shows: the windows of its active workspace that are on the canvas
    std::vector<CBox> windows;
    for (const auto& t : WS->space()->targets()) {
        const auto TARGET = t.lock();
        if (!TARGET || !TARGET->window() || !Layout::Floating::isCanvasWindow(TARGET->window()))
            continue;

        windows.emplace_back(TARGET->position());
    }

    if (windows.empty())
        return;

    // everything to show: the windows and the viewport of every monitor, in layout coordinates
    CBox world = windows.front();
    for (const auto& b : windows)
        world = unite(world, b);

    std::vector<CBox> viewports;
    for (const auto& m : State::monitorState()->monitors()) {
        if (!m->m_enabled || !m->m_activeWorkspace || !m->m_activeWorkspace->space() || !m->m_activeWorkspace->space()->algorithm() ||
            !m->m_activeWorkspace->space()->algorithm()->infinityActive())
            continue;

        const auto BOX = Layout::Floating::canvas()->visibleRect(m);
        viewports.emplace_back(BOX);
        world = unite(world, BOX);
    }

    if (world.w <= 1 || world.h <= 1)
        return;

    const double SCALE = monitor->m_scale;

    // never more than about a quarter of the monitor (small HiDPI screens)
    const double SHRINK = std::min(1.0, sc<double>(monitor->m_transformedSize.x) * 0.28 / (MAP_W * SCALE));
    const double MW     = MAP_W * SCALE * SHRINK;
    const double MH     = MAP_H * SCALE * SHRINK;
    const double MX    = sc<double>(monitor->m_transformedSize.x) - MW - MARGIN * SCALE;
    const double MY    = sc<double>(monitor->m_transformedSize.y) - MH - MARGIN * SCALE;

    // fit the world into the map box, keeping the aspect
    const double FIT  = std::min(MW / world.w, MH / world.h);
    const double OFFX = MX + (MW - world.w * FIT) / 2.0;
    const double OFFY = MY + (MH - world.h * FIT) / 2.0;

    const auto   MAPBOX = [&](const CBox& box) {
        return CBox{std::round(OFFX + (box.x - world.x) * FIT), std::round(OFFY + (box.y - world.y) * FIT), std::max(2.0, std::round(box.w * FIT)),
                    std::max(2.0, std::round(box.h * FIT))};
    };

    static auto PCPANEL  = CConfigValue<Config::INTEGER>("infinity:color_panel");
    static auto PCTILE   = CConfigValue<Config::INTEGER>("infinity:color_tile");
    static auto PCACCENT = CConfigValue<Config::INTEGER>("infinity:color_accent");

    CRectPassElement::SRectData panel;
    panel.box   = {MX, MY, MW, MH};
    panel.color = CHyprColor(*PCPANEL).modifyA(0.82F);
    panel.round = sc<int>(10.0 * SCALE);
    ctx.m_pass.add(makeUnique<CRectPassElement>(panel));

    // where the monitors look
    for (const auto& v : viewports) {
        CRectPassElement::SRectData view;
        view.box   = MAPBOX(v);
        view.color = CHyprColor(*PCACCENT).modifyA(0.30F);
        view.round = sc<int>(3.0 * SCALE);
        ctx.m_pass.add(makeUnique<CRectPassElement>(view));
    }

    // the windows of the page
    for (const auto& w : windows) {
        CRectPassElement::SRectData tile;
        tile.box   = MAPBOX(w);
        tile.color = CHyprColor(*PCTILE);
        tile.round = sc<int>(2.0 * SCALE);
        ctx.m_pass.add(makeUnique<CRectPassElement>(tile));
    }

    const CBox DAMAGE = {MX - 4, MY - 4, MW + 8, MH + 8};
    g_pHyprRenderer->damageBox(DAMAGE);
    monitor->scheduleFrame();
}
