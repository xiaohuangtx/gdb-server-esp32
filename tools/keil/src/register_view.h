#ifndef REGISTER_VIEW_H
#define REGISTER_VIEW_H

#include "debug_session.h"

/**
 * µVision's register window: which registers it lists (per core) and how
 * their values are shown and changed. Layout and item numbers follow Arm's
 * Cortex-M debug driver template, so the window looks as with ULINK.
 */
namespace register_view {

// Hands the register layout for this core to µVision (AG_CB_INITREGV)
void Install(const DebugSession::CoreInfo& core);

} // namespace register_view

#endif // REGISTER_VIEW_H
