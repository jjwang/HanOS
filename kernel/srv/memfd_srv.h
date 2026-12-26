/**-----------------------------------------------------------------------------

 @file    memfd_srv.h
 @brief   Spawn the userspace memfd server
 @details
 @verbatim

  Declares the memfd server spawn/status helpers.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#pragma once

#include <stdbool.h>

bool memfd_server_start(void);
bool memfd_server_active(void);
