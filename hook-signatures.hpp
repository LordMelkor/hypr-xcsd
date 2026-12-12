#pragma once
// Exact demangled signatures of the Hyprland functions hypr-xcsd hooks. The
// replacements in main.cpp are written against these; the plugin refuses to
// load if Hyprland's differ, and scripts/check-hook-symbols verifies a
// Hyprland binary against the same strings (used by CI before you update).
#define SIG_CLIENT_MESSAGE "CXWM::handleClientMessage(xcb_client_message_event_t*)"
#define SIG_READ_PROP      "CXWM::readProp(Hyprutils::Memory::CSharedPointer<CXWaylandSurface>, unsigned int, xcb_get_property_reply_t*)"
#define SIG_PASS "Render::CRenderPass::add(Hyprutils::Memory::CUniquePointer<IPassElement>&&)"
#define SIG_OPAQUE "CSurfacePassElement::opaqueRegion(Render::CRenderContext&)"
#define SIG_COORDS "Desktop::View::CSubsurface::coordsGlobal() const"
#define SIG_AT "CWLSurfaceResource::at(Hyprutils::Math::Vector2D const&, bool)"
#define SIG_BOX "Desktop::View::CWLSurface::getSurfaceBoxGlobal() const"
#define SIG_DAMAGE "Render::IHyprRenderer::damageSurface(Hyprutils::Memory::CSharedPointer<CWLSurfaceResource>, double, double, double)"
