/**-----------------------------------------------------------------------------

 @file    epoll_srv.h
 @brief   Spawn the userspace epoll server
 @details
 @verbatim

  Declares the epoll server spawn/status helpers.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#pragma once

#include <stdbool.h>

bool epoll_server_start(void);
bool epoll_server_active(void);
