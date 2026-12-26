/**-----------------------------------------------------------------------------

 @file    event_srv.h
 @brief   Spawn the userspace eventfd server
 @details
 @verbatim

  Declares the event server spawn/status helpers.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#pragma once

#include <stdbool.h>

bool event_server_start(void);
bool event_server_active(void);
