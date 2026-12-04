// Copyright (c) 2026, kyka-zavr.

#pragma once

#include "../desktop/DesktopTypes.hpp"
#include "../helpers/memory/Memory.hpp"
#include "../render/Context.hpp"

namespace Minimap {
    // A small map in the corner of the focused monitor: the windows of the current canvas page and where every monitor looks.
    class CMinimap {
      public:
        CMinimap()  = default;
        ~CMinimap() = default;

        void draw(Render::CRenderContext& ctx, PHLMONITOR monitor);
    };

    UP<CMinimap>& minimap();
}
