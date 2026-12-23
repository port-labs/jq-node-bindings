#ifndef SRC_EXEC_ASYNC_H_
#define SRC_EXEC_ASYNC_H_

#include <stddef.h>

#include "src/binding.h"

/* execAsync runs on the addon's own threads, not libuv's threadpool, so jq can't hold up fs, dns
 * and zlib work queued there. JQ_NODE_BINDINGS_THREADS sets how many; 4 matches libuv's default. */
size_t jq_thread_count();

/* Sets up execAsync for this Node environment (the main thread or a Worker). Returns false with a
 * JS error thrown on failure. */
bool InitExecAsync(napi_env env);

napi_value ExecAsync(napi_env env, napi_callback_info info);

/* execAsyncMany(json, filters, timeoutSec): runs every filter on one parsed input, on one jq
 * thread, and resolves with one slot per filter: its JSON text, undefined, or { message }. */
napi_value ExecAsyncMany(napi_env env, napi_callback_info info);

#endif
