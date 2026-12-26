/**-----------------------------------------------------------------------------

 @file    signalfd_srv.h
 @brief   Spawn the userspace signalfd server
 @details
 @verbatim

  Declares the signalfd server spawn/status helpers.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#pragma once

#include <stdbool.h>

bool signalfd_server_start(void);
bool signalfd_server_active(void);
