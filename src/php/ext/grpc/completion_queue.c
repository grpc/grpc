/*
 *
 * Copyright 2015 gRPC authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 */

#include "completion_queue.h"
#include "call_credentials.h"

grpc_completion_queue *completion_queue;

void grpc_php_init_completion_queue(TSRMLS_D) {
  completion_queue = grpc_completion_queue_create_for_pluck(NULL);
}

void grpc_php_shutdown_completion_queue(TSRMLS_D) {
  grpc_completion_queue_shutdown(completion_queue);
  grpc_completion_queue_destroy(completion_queue);
}

grpc_event grpc_php_completion_queue_pluck(void *tag) {
#ifdef PHP_GRPC_ZTS_PLUGIN
  gpr_timespec backoff = gpr_time_add(gpr_now(GPR_CLOCK_MONOTONIC),
                                     gpr_time_from_millis(50, GPR_TIMESPAN));
  grpc_php_plugin_wait_begin();
  while (grpc_php_plugin_active()) {
    grpc_php_plugin_service();
    gpr_timespec now = gpr_now(GPR_CLOCK_MONOTONIC);
    gpr_timespec deadline = gpr_time_add(
        now, gpr_time_from_millis(gpr_time_cmp(now, backoff) < 0 ? 1 : 10,
                                  GPR_TIMESPAN));
    grpc_event event = grpc_completion_queue_pluck(completion_queue, tag,
                                                  deadline, NULL);
    if (event.type != GRPC_QUEUE_TIMEOUT) {
      grpc_php_plugin_wait_end();
      return event;
    }
    if (gpr_time_cmp(gpr_now(GPR_CLOCK_MONOTONIC), deadline) < 0) {
      gpr_sleep_until(deadline);
    }
  }
  grpc_event event = grpc_completion_queue_pluck(
      completion_queue, tag, gpr_inf_future(GPR_CLOCK_REALTIME), NULL);
  /* Pending exceptions are delivered after the awaited event. */
  grpc_php_plugin_wait_end();
  return event;
#else
  return grpc_completion_queue_pluck(completion_queue, tag,
                                     gpr_inf_future(GPR_CLOCK_REALTIME), NULL);
#endif
}
