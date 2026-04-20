/*
 * Copyright © 2026 Microsoft Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include "vk_async_event.h"

#include <assert.h>
#include <stdio.h>

#include "util/macros.h"
#include "util/os_time.h"

#ifndef _WIN32
#include <errno.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#else
#include <stdbool.h>
#include <windows.h>
#endif

VkResult
vk_async_event_create(HANDLE *event_out)
{
#ifdef _WIN32
   HANDLE event = CreateEventA(NULL, false, false, NULL);
   if (event == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
#else
   int event = eventfd(0, EFD_CLOEXEC);
   if (event < 0)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
#endif

   *event_out = (HANDLE)(intptr_t)event;

   return VK_SUCCESS;
}

VkResult
vk_async_event_wait(HANDLE event, uint64_t abs_timeout_ns)
{
   /* We loop because poll() can return early due to an interrupt. */
   do {
#ifdef _WIN32
      DWORD timeout_ms = INFINITE;
#else
      int timeout_ms = -1;
#endif

      if (abs_timeout_ns != OS_TIMEOUT_INFINITE) {
         const uint64_t now_ns = os_time_get_nano();
         const uint64_t rel_timeout_ns =
            abs_timeout_ns > now_ns ? abs_timeout_ns - now_ns : 0;

         /* Round up without overflowing */
         const uint64_t rel_timeout_ms =
            rel_timeout_ns / 1000000 + (rel_timeout_ns % 1000000 != 0);
         timeout_ms = MIN2(rel_timeout_ms, INT32_MAX);
      }

#ifdef _WIN32
      const DWORD ret = WaitForSingleObject(event, timeout_ms);
      if (ret == WAIT_OBJECT_0)
         return VK_SUCCESS;
      else if (ret != WAIT_TIMEOUT)
         return VK_ERROR_UNKNOWN;
#else
      struct pollfd event_poll = {
         .fd = (intptr_t)event,
         .events = POLLIN,
      };
      const int ret = poll(&event_poll, 1, timeout_ms);
      if (ret > 0) {
         assert(event_poll.revents & POLLIN);
         return VK_SUCCESS;
      } else if (ret < 0 && errno != EINTR && errno != EAGAIN) {
         return VK_ERROR_UNKNOWN;
      }
#endif
   } while (os_time_get_nano() < abs_timeout_ns);

   return VK_TIMEOUT;
}

void
vk_async_event_close(HANDLE event)
{
#ifdef _WIN32
   CloseHandle(event);
#else
   close((intptr_t)event);
#endif
}
