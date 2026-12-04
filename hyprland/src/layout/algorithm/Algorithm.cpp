#include "Algorithm.hpp"

#include "FloatingAlgorithm.hpp"
#include "TiledAlgorithm.hpp"
#include "floating/default/DefaultFloatingAlgorithm.hpp"
#include "floating/infinity/InfinityCanvas.hpp"
#include "floating/infinity/InfinityFloatingAlgorithm.hpp"
#include "../target/WindowTarget.hpp"
#include "../space/Space.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../desktop/history/WindowHistoryTracker.hpp"
#include "../../config/shared/actions/ConfigActions.hpp"
#include "../../desktop/state/FocusState.hpp"
#include "../../output/Monitor.hpp"
#include "../../render/Renderer.hpp"

#include "../../debug/log/Logger.hpp"
#include "../../config/ConfigValue.hpp"
#include "../../managers/eventLoop/EventLoopManager.hpp"
#include "../../managers/eventLoop/EventLoopTimer.hpp"

#include <chrono>
#include <cmath>

using namespace Layout;

SP<CAlgorithm> CAlgorithm::create(UP<ITiledAlgorithm>&& tiled, UP<IFloatingAlgorithm>&& floating, SP<CSpace> space) {
    auto algo                  = SP<CAlgorithm>(new CAlgorithm(std::move(tiled), std::move(floating), space));
    algo->m_self               = algo;
    algo->m_tiled->m_parent    = algo;
    algo->m_floating->m_parent = algo;
    return algo;
}

CAlgorithm::CAlgorithm(UP<ITiledAlgorithm>&& tiled, UP<IFloatingAlgorithm>&& floating, SP<CSpace> space) :
    m_tiled(std::move(tiled)), m_floating(std::move(floating)), m_space(space) {
    ;
}

void CAlgorithm::addTarget(SP<ITarget> target) {
    // in Infinity mode nothing is tiled: new windows are free-floating on the plane
    if (infinityActive() && !target->floating())
        target->setFloating(true);

    const bool SHOULD_FLOAT = target->floating();

    if (SHOULD_FLOAT) {
        m_floatingTargets.emplace_back(target);
        m_floating->newTarget(target);
    } else {
        m_tiledTargets.emplace_back(target);
        m_tiled->newTarget(target);
    }
}

void CAlgorithm::removeTarget(SP<ITarget> target) {
    const bool IS_FLOATING = std::ranges::contains(m_floatingTargets, target);

    if (IS_FLOATING) {
        std::erase(m_floatingTargets, target);
        m_floating->removeTarget(target);
        return;
    }

    const bool IS_TILED = std::ranges::contains(m_tiledTargets, target);

    if (IS_TILED) {
        std::erase(m_tiledTargets, target);
        m_tiled->removeTarget(target);
        return;
    }

    LOG(Log::ERR, "BUG THIS: CAlgorithm::removeTarget, but not found");
}

void CAlgorithm::moveTarget(SP<ITarget> target, std::optional<Vector2D> focalPoint, bool reposition) {
    // a window moved onto an Infinity workspace becomes free-floating too, except when leaving the mode (setInfinity)
    if (infinityActive() && !m_leavingInfinity && !target->floating())
        target->setFloating(true);

    const bool SHOULD_FLOAT = target->floating();

    if (SHOULD_FLOAT) {
        m_floatingTargets.emplace_back(target);
        if (reposition)
            m_floating->newTarget(target);
        else
            m_floating->movedTarget(target, focalPoint);
    } else {
        m_tiledTargets.emplace_back(target);
        if (reposition)
            m_tiled->newTarget(target);
        else
            m_tiled->movedTarget(target, focalPoint);
    }
}

SP<CSpace> CAlgorithm::space() const {
    return m_space.lock();
}

void CAlgorithm::setFloating(SP<ITarget> target, bool floating, bool reposition) {
    removeTarget(target);

    g_pHyprRenderer->damageWindow(target->window());

    target->setFloating(floating);

    moveTarget(target, std::nullopt, reposition);

    g_pHyprRenderer->damageWindow(target->window());
}

size_t CAlgorithm::tiledTargets() const {
    return m_tiledTargets.size();
}

size_t CAlgorithm::floatingTargets() const {
    return m_floatingTargets.size();
}

void CAlgorithm::recalculate(eRecalculateReason reason) {
    m_tiled->recalculate(reason);
    m_floating->recalculate(reason);
}

void CAlgorithm::recenter(SP<ITarget> t) {
    if (t->floating())
        m_floating->recenter(t);
}

bool CAlgorithm::infinityActive() const {
    return dynamic_cast<Floating::CInfinityFloatingAlgorithm*>(m_floating.get());
}

// replaces the floating algorithm without letting the new one move already placed windows; preservePlaced = false when the
// new algorithm places them itself
void CAlgorithm::swapFloatingAlgo(UP<IFloatingAlgorithm>&& algo, bool preservePlaced) {
    std::vector<std::pair<SP<ITarget>, CBox>> placed;
    if (preservePlaced) {
        for (const auto& t : m_floatingTargets) {
            if (const auto TARGET = t.lock(); TARGET)
                placed.emplace_back(TARGET, TARGET->position());
        }
    }

    updateFloatingAlgo(std::move(algo));

    for (const auto& [target, box] : placed) {
        if (target->position() == box)
            continue;

        target->setPositionGlobal(box);
        target->warpPositionSize();
    }
}

// leaving the canvas: glide the windows to their tiled places instead of jumping (infinity:motion_ms)
static SP<CEventLoopTimer>                   s_targetMotionTimer;
static std::vector<std::pair<WP<ITarget>, CBox>> s_targetMotionFrom, s_targetMotionTo;
static std::chrono::steady_clock::time_point s_targetMotionStart;
static int                                   s_targetMotionMs = 1;

static void startTargetMotion(const std::vector<std::pair<SP<ITarget>, CBox>>& before) {
    static auto PMOTION = CConfigValue<Config::INTEGER>("infinity:motion_ms");
    const int   MS      = std::clamp(sc<int>(*PMOTION), 0, 600);
    if (MS <= 0)
        return;

    s_targetMotionFrom.clear();
    s_targetMotionTo.clear();

    for (const auto& [target, from] : before) {
        if (!target)
            continue;

        const auto TO = target->position();
        if (TO.pos() == from.pos() && TO.size() == from.size())
            continue;

        s_targetMotionFrom.emplace_back(target, from);
        s_targetMotionTo.emplace_back(target, TO);
    }

    if (s_targetMotionFrom.empty())
        return;

    s_targetMotionStart = std::chrono::steady_clock::now();
    s_targetMotionMs    = MS;

    if (!s_targetMotionTimer) {
        s_targetMotionTimer = makeShared<CEventLoopTimer>(
            std::nullopt,
            [](SP<CEventLoopTimer> self, void*) {
                const float T = std::clamp(std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - s_targetMotionStart).count() / sc<float>(s_targetMotionMs), 0.F, 1.F);
                const float E = 1.F - std::pow(1.F - T, 3.F);

                for (size_t i = 0; i < s_targetMotionFrom.size(); ++i) {
                    const auto TARGET = s_targetMotionFrom[i].first.lock();
                    if (!TARGET)
                        continue;

                    const auto& FROM = s_targetMotionFrom[i].second;
                    const auto& TO   = s_targetMotionTo[i].second;

                    const CBox BOX = {FROM.pos() + (TO.pos() - FROM.pos()) * E, FROM.size() + (TO.size() - FROM.size()) * E};
                    g_pHyprRenderer->damageWindow(TARGET->window());
                    TARGET->setPositionGlobal(BOX);
                    TARGET->warpPositionSize();
                    g_pHyprRenderer->damageWindow(TARGET->window());
                }

                if (T >= 1.F)
                    self->updateTimeout(std::nullopt);
                else
                    self->updateTimeout(std::chrono::milliseconds(16));
            },
            nullptr);
        g_pEventLoopManager->addTimer(s_targetMotionTimer);
    }

    s_targetMotionTimer->updateTimeout(std::chrono::milliseconds(16));
}

void CAlgorithm::setInfinity(bool on) {
    if (on == infinityActive())
        return;

    if (on) {
        std::vector<std::pair<SP<ITarget>, CBox>> tiled;
        for (const auto& t : m_tiledTargets) {
            const auto TARGET = t.lock();
            if (!TARGET)
                continue;

            // the tile box includes gaps and borders: keep the window's real geometry so nothing jumps
            const auto WINDOW = TARGET->window();
            const auto BOX    = WINDOW ? CBox{WINDOW->position(Desktop::View::IGeometric::GEOMETRIC_GOAL), WINDOW->size(Desktop::View::IGeometric::GEOMETRIC_GOAL)} : TARGET->position();

            tiled.emplace_back(TARGET, BOX);
        }

        std::vector<SP<ITarget>> all;
        all.reserve(m_tiledTargets.size() + m_floatingTargets.size());
        for (const auto& t : m_tiledTargets) {
            if (const auto TARGET = t.lock(); TARGET)
                all.emplace_back(TARGET);
        }
        for (const auto& t : m_floatingTargets) {
            if (const auto TARGET = t.lock(); TARGET)
                all.emplace_back(TARGET);
        }

        // windows that were on the canvas before the last exit bring the plane back to the view they were left at
        Floating::CInfinityFloatingAlgorithm::prepareCanvas(all);

        auto  algo = makeUnique<Floating::CInfinityFloatingAlgorithm>();
        auto* raw  = algo.get();

        for (const auto& t : m_floatingTargets) {
            if (const auto TARGET = t.lock(); TARGET)
                raw->rememberFloatingBefore(TARGET);
        }

        // the Infinity algorithm places the windows itself: it keeps their places or restores the ones from the last time
        swapFloatingAlgo(std::move(algo), false);

        // tiled windows stay exactly where they are, they just become free
        for (const auto& [target, box] : tiled) {
            setFloating(target, true);

            // a window that was on the canvas before the last exit goes back to its place and size
            if (!raw->restoreCanvasBox(target)) {
                target->setPositionGlobal(box);
                target->warpPositionSize();
            }

            raw->adopt(target);
        }

        return;
    }

    auto* infinity = dynamic_cast<Floating::CInfinityFloatingAlgorithm*>(m_floating.get());
    infinity->storeCanvasBoxes();

    static auto PMOTION  = CConfigValue<Config::INTEGER>("infinity:motion_ms");
    const bool  ANIMATED = std::clamp(sc<int>(*PMOTION), 0, 600) > 0;

    // the windows animate from where they are on screen to their tiled places, so the plane is not reset first
    if (!ANIMATED)
        infinity->resetView();

    std::vector<SP<ITarget>> toTile;
    for (const auto& t : m_floatingTargets) {
        if (const auto TARGET = t.lock(); TARGET && !infinity->wasFloatingBefore(TARGET))
            toTile.emplace_back(TARGET);
    }

    std::vector<std::pair<SP<ITarget>, CBox>> motionFrom;
    motionFrom.reserve(m_floatingTargets.size());
    for (const auto& t : m_floatingTargets) {
        if (const auto TARGET = t.lock(); TARGET)
            motionFrom.emplace_back(TARGET, TARGET->position());
    }

    // the closest free place in the tiled layout is picked from where the window was
    m_leavingInfinity = true;
    for (const auto& target : toTile) {
        const auto FOCAL = target->position().middle();

        removeTarget(target);
        g_pHyprRenderer->damageWindow(target->window());
        target->setFloating(false);
        moveTarget(target, FOCAL, false);
        g_pHyprRenderer->damageWindow(target->window());
    }
    m_leavingInfinity = false;

    // overlay windows (the settings window) are ordinary windows again outside the mode
    for (const auto& t : m_floatingTargets) {
        const auto TARGET = t.lock();
        const auto WINDOW = TARGET ? TARGET->window() : nullptr;
        if (Floating::isOverlayWindow(WINDOW) && (WINDOW->m_state & Desktop::View::WINDOW_STATE_PINNED))
            Config::Actions::pinWindow(Config::Actions::TOGGLE_ACTION_DISABLE, WINDOW);
    }

    swapFloatingAlgo(makeUnique<Floating::CDefaultFloatingAlgorithm>(), false);

    // glide the windows from their canvas places to the tiled ones
    if (ANIMATED)
        startTargetMotion(motionFrom);
}

void CAlgorithm::panInfinity(const Vector2D& Δ, bool animate) {
    if (auto* infinity = dynamic_cast<Floating::CInfinityFloatingAlgorithm*>(m_floating.get()); infinity) {
        if (animate)
            infinity->panAnimated(Δ);
        else
            infinity->pan(Δ);
    }
}

// "infinity fit": zoom out (or in) so every window of this page is visible on the workspace's monitor
void CAlgorithm::fitInfinity() {
    auto* infinity = dynamic_cast<Floating::CInfinityFloatingAlgorithm*>(m_floating.get());
    if (!infinity)
        return;

    bool have = false;
    CBox bounds;
    for (const auto& t : m_floatingTargets) {
        const auto TARGET = t.lock();
        if (!TARGET)
            continue;

        const auto BOX = TARGET->position();
        if (!have) {
            bounds = BOX;
            have   = true;
            continue;
        }

        const double X0 = std::min(bounds.x, BOX.x);
        const double Y0 = std::min(bounds.y, BOX.y);
        const double X1 = std::max(bounds.x + bounds.w, BOX.x + BOX.w);
        const double Y1 = std::max(bounds.y + bounds.h, BOX.y + BOX.h);
        bounds          = CBox{X0, Y0, X1 - X0, Y1 - Y0};
    }

    if (!have)
        return;

    const auto MONITOR = m_space.lock() && m_space.lock()->workspace() ? m_space.lock()->workspace()->m_monitor.lock() : nullptr;
    if (!MONITOR)
        return;

    constexpr double PAD = 48.0;
    const double     W   = std::max(1.0, bounds.w);
    const double     H   = std::max(1.0, bounds.h);
    const double     Z   = std::clamp(std::min((MONITOR->m_size.x - PAD * 2) / W, (MONITOR->m_size.y - PAD * 2) / H), 0.1, 4.0);

    const auto CENTER    = bounds.pos() + bounds.size() / 2.0;
    const auto MONCENTER = MONITOR->m_position + MONITOR->m_size / 2.0;

    infinity->fitTo(Floating::canvas()->view() - (MONCENTER / Z - CENTER), sc<float>(Z));
}

void CAlgorithm::zoomInfinity(float mult, std::optional<Vector2D> anchor) {
    auto* infinity = dynamic_cast<Floating::CInfinityFloatingAlgorithm*>(m_floating.get());
    if (!infinity)
        return;

    // the anchor is given monitor-local (default: the middle of the monitor), the zoom works in layout coordinates
    const auto MONITOR = m_space.lock() && m_space.lock()->workspace() ? m_space.lock()->workspace()->m_monitor.lock() : nullptr;
    infinity->zoomByAnimated(mult, anchor.value_or(MONITOR ? MONITOR->m_size / 2.F : Vector2D{}) + (MONITOR ? MONITOR->m_position : Vector2D{}));
}

float CAlgorithm::infinityZoom() const {
    if (const auto* infinity = dynamic_cast<const Floating::CInfinityFloatingAlgorithm*>(m_floating.get()); infinity)
        return infinity->zoom();
    return 1.F;
}

Config::ErrorResult CAlgorithm::infinityMsg(const std::string_view& sv) {
    // sv is the part after "infinity"
    const auto ARGS = std::string{sv.substr(sv.find_first_not_of(' ') == std::string_view::npos ? sv.size() : sv.find_first_not_of(' '))};

    if (ARGS == "toggle") {
        setInfinity(!infinityActive());
        return {};
    }
    if (ARGS == "on" || ARGS == "off") {
        setInfinity(ARGS == "on");
        return {};
    }
    if (ARGS == "fit") {
        fitInfinity();
        return {};
    }
    if (ARGS.starts_with("pan ")) {
        if (!infinityActive())
            return Config::configError("infinity pan: the mode is not active on this workspace", Config::eConfigErrorLevel::WARNING, Config::eConfigErrorCode::INVALID_STATE);

        double x = 0, y = 0;
        if (std::sscanf(ARGS.c_str() + 4, "%lf %lf", &x, &y) != 2)
            return Config::configError("infinity pan: expected two numbers", Config::eConfigErrorLevel::ERROR, Config::eConfigErrorCode::INVALID_ARGUMENT);

        panInfinity({x, y}, true);
        return {};
    }

    if (ARGS.starts_with("zoom ")) {
        if (!infinityActive())
            return Config::configError("infinity zoom: the mode is not active on this workspace", Config::eConfigErrorLevel::WARNING, Config::eConfigErrorCode::INVALID_STATE);

        double mult = 0, ax = 0, ay = 0;
        const int N = std::sscanf(ARGS.c_str() + 5, "%lf %lf %lf", &mult, &ax, &ay);
        if ((N != 1 && N != 3) || mult <= 0)
            return Config::configError("infinity zoom: expected <multiplier> [<anchor x> <anchor y>]", Config::eConfigErrorLevel::ERROR, Config::eConfigErrorCode::INVALID_ARGUMENT);

        zoomInfinity(mult, N == 3 ? std::optional<Vector2D>{{ax, ay}} : std::nullopt);
        return {};
    }

    return Config::configError("infinity: unknown command, expected toggle, on, off, pan <dx> <dy> or zoom <multiplier> [<ax> <ay>]", Config::eConfigErrorLevel::ERROR,
                               Config::eConfigErrorCode::INVALID_ARGUMENT);
}

Config::ErrorResult CAlgorithm::layoutMsg(const std::string_view& sv) {
    if (sv == "infinity" || sv.starts_with("infinity "))
        return infinityMsg(sv.substr(sizeof("infinity") - 1));

    if (const auto ret = m_floating->layoutMsg(sv); !ret)
        return ret;
    return m_tiled->layoutMsg(sv);
}

std::optional<Vector2D> CAlgorithm::predictSizeForNewTiledTarget() {
    return m_tiled->predictSizeForNewTarget();
}

void CAlgorithm::resizeTarget(const Vector2D& Δ, SP<ITarget> target, eRectCorner corner) {
    if (target->floating())
        m_floating->resizeTarget(Δ, target, corner);
    else
        m_tiled->resizeTarget(Δ, target, corner);
}

void CAlgorithm::moveTarget(const Vector2D& Δ, SP<ITarget> target) {
    if (target->floating())
        m_floating->moveTarget(Δ, target);
}

void CAlgorithm::swapTargets(SP<ITarget> a, SP<ITarget> b) {
    auto swapFirst = [&a, &b](std::vector<WP<ITarget>>& targets) -> bool {
        auto ia = std::ranges::find(targets, a);
        auto ib = std::ranges::find(targets, b);

        if (ia != std::ranges::end(targets) && ib != std::ranges::end(targets)) {
            std::iter_swap(ia, ib);
            return true;
        } else if (ia != std::ranges::end(targets))
            *ia = b;
        else if (ib != std::ranges::end(targets))
            *ib = a;

        return false;
    };

    if (!swapFirst(m_tiledTargets))
        swapFirst(m_floatingTargets);

    const WP<IModeAlgorithm> algA = a->floating() ? WP<IModeAlgorithm>(m_floating) : WP<IModeAlgorithm>(m_tiled);
    const WP<IModeAlgorithm> algB = b->floating() ? WP<IModeAlgorithm>(m_floating) : WP<IModeAlgorithm>(m_tiled);

    algA->swapTargets(a, b);
    if (algA != algB)
        algB->swapTargets(b, a);
}

void CAlgorithm::moveTargetInDirection(SP<ITarget> t, Math::eDirection dir, bool silent) {
    if (t->floating())
        m_floating->moveTargetInDirection(t, dir, silent);
    else
        m_tiled->moveTargetInDirection(t, dir, silent);
}

void CAlgorithm::updateFloatingAlgo(UP<IFloatingAlgorithm>&& algo) {
    algo->m_parent = m_self;

    const auto FOCUSED_WINDOW = Desktop::focusState()->window();
    const auto FOCUSED_TARGET = FOCUSED_WINDOW ? FOCUSED_WINDOW->layoutTarget() : nullptr;

    for (const auto& t : m_floatingTargets) {
        const auto TARGET = t.lock();
        if (!TARGET)
            continue;

        // Unhide windows when switching layouts to prevent them from being permanently lost
        const auto WINDOW = TARGET->window();
        if (WINDOW)
            WINDOW->setHidden(false);

        m_floating->removeTarget(TARGET);
        algo->newTarget(TARGET);
    }

    if (FOCUSED_TARGET && FOCUSED_TARGET->space() == m_space && FOCUSED_TARGET->floating())
        Desktop::focusState()->fullWindowFocus(FOCUSED_WINDOW, Desktop::eFocusReason::FOCUS_REASON_DESKTOP_STATE_CHANGE);

    m_floating = std::move(algo);
}

void CAlgorithm::updateTiledAlgo(UP<ITiledAlgorithm>&& algo) {
    algo->m_parent = m_self;

    const auto FOCUSED_WINDOW = Desktop::focusState()->window();
    const auto FOCUSED_TARGET = FOCUSED_WINDOW ? FOCUSED_WINDOW->layoutTarget() : nullptr;

    for (const auto& t : m_tiledTargets) {
        const auto TARGET = t.lock();
        if (!TARGET)
            continue;

        // Unhide windows when switching layouts to prevent them from being permanently lost
        // This is a safeguard for layouts (including third-party plugins) that use setHidden
        const auto WINDOW = TARGET->window();
        if (WINDOW)
            WINDOW->setHidden(false);

        m_tiled->removeTarget(TARGET);
        algo->newTarget(TARGET);
    }

    if (FOCUSED_TARGET && FOCUSED_TARGET->space() == m_space && !FOCUSED_TARGET->floating())
        Desktop::focusState()->fullWindowFocus(FOCUSED_WINDOW, Desktop::eFocusReason::FOCUS_REASON_DESKTOP_STATE_CHANGE);

    m_tiled = std::move(algo);
}

const UP<ITiledAlgorithm>& CAlgorithm::tiledAlgo() const {
    return m_tiled;
}

const UP<IFloatingAlgorithm>& CAlgorithm::floatingAlgo() const {
    return m_floating;
}

SP<ITarget> CAlgorithm::getNextCandidate(SP<ITarget> old) {
    static auto FOCUSONCLOSE = CConfigValue<Hyprlang::INT>("input:focus_on_close");

    if (old->floating() || *FOCUSONCLOSE == 2) {
        // use window history to determine best target
        for (const auto& w : Desktop::History::windowTracker()->fullHistory() | std::views::reverse) {
            if (!w->m_workspace || w->m_workspace->space() != m_space || !w->layoutTarget() || !w->layoutTarget()->space())
                continue;

            return w->layoutTarget();
        }

        // no history, fall back
    } else {
        // ask the layout
        const auto CANDIDATE = m_tiled->getNextCandidate(old);
        if (CANDIDATE)
            return CANDIDATE;

        // no candidate, fall back
    }

    // fallback: try to focus anything
    if (!m_tiledTargets.empty())
        return m_tiledTargets.back().lock();
    if (!m_floatingTargets.empty())
        return m_floatingTargets.back().lock();

    // god damn it, maybe empty?
    return nullptr;
}

void CAlgorithm::setTargetGeom(const CBox& box, SP<ITarget> target) {
    if (!target->floating() || !std::ranges::contains(m_floatingTargets, target))
        return;

    m_floating->setTargetGeom(box, target);
}
