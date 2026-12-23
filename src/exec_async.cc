#include "src/exec_async.h"

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <stdlib.h>
#include <string>
#include <thread>
#include <vector>

#include <uv.h>

#include "src/napi_convert.h"
#include "src/program_cache.h"

size_t jq_thread_count() {
    static const size_t count = [] {
        const char* value = getenv("JQ_NODE_BINDINGS_THREADS");
        int n = value != nullptr ? atoi(value) : 0;
        return n > 0 ? static_cast<size_t>(n) : static_cast<size_t>(4);
    }();
    return count;
}

namespace {

/* Per Node environment (the main thread and each Worker): the thread-safe function that brings
 * results back to its JS thread, and how many calls are in flight. Only that JS thread touches
 * pending. Node frees the thread-safe function when the environment shuts down, even while jq
 * threads still hold it, so jq threads call it only under mutex and while closed is false. */
struct EnvData {
    napi_threadsafe_function tsfn;
    size_t pending = 0;
    std::mutex mutex;
    bool closed = false;
};

/* One filter's outcome. */
struct FilterResult {
    bool success = false;
    bool is_undefined = false;  // the filter produced no output
    std::string result;         // JSON text
    std::string error;
};

struct AsyncWork {
    /* input */
    std::string json;
    std::vector<std::string> filters;
    bool many = false;  // execAsyncMany: resolve with an array
    unsigned int timeout_sec = default_timeout_sec;
    /* promise */
    napi_deferred deferred;
    std::shared_ptr<EnvData> env_data;  // outlives the environment if a jq thread still holds the work
    /* output, one per filter */
    std::vector<FilterResult> results;
};

/* The call's input, parsed on first use and shared by its filters. */
class SharedInput {
public:
    explicit SharedInput(std::string& json) : json(json) {}
    ~SharedInput() { jv_free(value); }

    jv get() {
        if (!parsed) {
            value = jv_parse_sized(json.c_str(), json.size());
            std::string().swap(json);
            parsed = true;
        }
        return value;  // still owned here; callers copy it
    }

private:
    std::string& json;
    jv value = jv_invalid();
    bool parsed = false;
};

/* Runs filter with one program from the cache. Runs on a jq thread. */
void RunFilter(const std::string& filter, SharedInput& shared_input, unsigned int timeout_sec, FilterResult& out) {
    if (filter.empty()) {
        out.error = "Invalid filter input";
        return;
    }
    ProgramCache::Entry* entry;
    jq_state* jq = program_cache().acquire(filter, &entry, out.error);
    if (jq == nullptr) return;
    // Parsed after the compile, so a compile error is reported before an invalid input.
    jv input = shared_input.get();
    if (!jv_is_valid(input)) {
        out.error = "Invalid JSON input";
        program_cache().release(entry, jq);
        return;
    }
    jq_set_input_cb(jq, NULL, NULL);
    jq_start(jq, jv_copy(input), 0);

    // The result is serialized before the program goes back: its values may share memory with
    // the program's state, and jv reference counts are not thread-safe.
    jv result = jq_next(jq, timeout_sec);
    if (jv_get_kind(result) == JV_KIND_INVALID) {
        jv msg = jv_invalid_get_msg(jv_copy(result));
        if (jv_get_kind(msg) == JV_KIND_STRING) {
            out.error = std::string("jq: error: ") + jv_string_value(msg);
        } else {
            out.is_undefined = true;
            out.success = true;
        }
        jv_free(msg);
        jv_free(result);
    } else {
        jv dump = jv_dump_string(result, JV_PRINT_INVALID);
        if (jv_is_valid(dump)) {
            out.result.assign(jv_string_value(dump), jv_string_length_bytes(jv_copy(dump)));
            out.success = true;
        } else {
            out.error = "failed to get result";
        }
        jv_free(dump);
    }
    // The program holds the input until its next start, and an idle program can next start on
    // another thread. Filters of one batch share the input, so drop it here: every reference
    // count change on it then happens on this thread.
    jq_start(jq, jv_null(), 0);
    program_cache().release(entry, jq);
}

/* Runs on a jq thread. */
void RunJq(AsyncWork* work) {
    work->results.resize(work->filters.size());
    SharedInput input(work->json);
    for (size_t i = 0; i < work->filters.size(); i++) {
        RunFilter(work->filters[i], input, work->timeout_sec, work->results[i]);
    }
}

/* A filter's result as JS: its JSON text, or undefined when it produced no output. JS parses the
 * text: JSON.parse builds the value much faster than parsing it again into jq values and
 * converting those one property at a time. */
bool ResultToNapi(napi_env env, const FilterResult& r, napi_value* out) {
    if (r.is_undefined) return napi_get_undefined(env, out) == napi_ok;
    return napi_create_string_utf8(env, r.result.data(), r.result.size(), out) == napi_ok;
}

/* Resolves an execAsyncMany promise with one slot per filter: the result, or { message } for an
 * error. */
void ResolveMany(napi_env env, AsyncWork* work) {
    napi_value slots;
    napi_create_array_with_length(env, work->results.size(), &slots);
    for (size_t i = 0; i < work->results.size(); i++) {
        const FilterResult& r = work->results[i];
        napi_value slot;
        if (r.success) {
            if (!ResultToNapi(env, r, &slot)) {
                reject_with_error_message(env, work->deferred, "error creating napi string");
                return;
            }
        } else {
            napi_value message;
            napi_create_string_utf8(env, r.error.c_str(), NAPI_AUTO_LENGTH, &message);
            napi_create_object(env, &slot);
            napi_set_named_property(env, slot, "message", message);
        }
        napi_set_element(env, slots, i, slot);
    }
    napi_resolve_deferred(env, work->deferred, slots);
}

void ResolveOne(napi_env env, AsyncWork* work) {
    const FilterResult& r = work->results[0];
    if (!r.success) {
        reject_with_error_message(env, work->deferred, r.error.empty() ? "Got error from async work" : r.error);
        return;
    }
    napi_value ret;
    if (!ResultToNapi(env, r, &ret)) {
        reject_with_error_message(env, work->deferred, "error creating napi string");
        return;
    }
    napi_resolve_deferred(env, work->deferred, ret);
}

/* Runs on the JS thread that made the call. */
void CompleteOnJsThread(napi_env env, napi_value, void*, void* data) {
    AsyncWork* work = static_cast<AsyncWork*>(data);
    if (env == nullptr) {  // the environment is shutting down
        delete work;
        return;
    }
    EnvData* env_data = work->env_data.get();
    if (--env_data->pending == 0) {
        // Nothing in flight: don't keep the process alive.
        napi_unref_threadsafe_function(env, env_data->tsfn);
    }
    if (work->many) {
        ResolveMany(env, work);
    } else {
        ResolveOne(env, work);
    }
    delete work;
}

/* The addon's jq threads and their queue. Allocated once and never freed: the threads run until the
 * process exits, and destroying the mutex or queue at exit under them would crash. */
class JqThreads {
public:
    explicit JqThreads(size_t count) {
        // jq recurses on nested values, so its stack need grows with the value's depth. The default
        // thread stack is 512 KB on macOS; give jq threads 8 MB like the main thread. Never joined.
        uv_thread_options_t options;
        options.flags = UV_THREAD_HAS_STACK_SIZE;
        options.stack_size = 8 * 1024 * 1024;
        for (size_t i = 0; i < count; i++) {
            uv_thread_t thread;
            if (uv_thread_create_ex(&thread, &options, [](void* self) { static_cast<JqThreads*>(self)->run(); }, this) != 0) {
                std::thread(&JqThreads::run, this).detach();  // as before, with the default stack
            }
        }
    }

    void push(AsyncWork* work) {
        {
            std::lock_guard<std::mutex> guard(mutex);
            queue.push_back(work);
        }
        ready.notify_one();
    }

private:
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<AsyncWork*> queue;

    void run() {
        for (;;) {
            AsyncWork* work;
            {
                std::unique_lock<std::mutex> lock(mutex);
                ready.wait(lock, [this] { return !queue.empty(); });
                work = queue.front();
                queue.pop_front();
            }
            RunJq(work);
            std::shared_ptr<EnvData> env_data = work->env_data;
            {
                std::lock_guard<std::mutex> guard(env_data->mutex);
                if (!env_data->closed &&
                    napi_call_threadsafe_function(env_data->tsfn, work, napi_tsfn_nonblocking) == napi_ok) {
                    work = nullptr;  // the JS thread owns it now
                }
            }
            delete work;  // the environment is shutting down; nobody waits for the promise
        }
    }
};

JqThreads* jq_threads() {
    static JqThreads* threads = new JqThreads(jq_thread_count());
    return threads;
}

}  // namespace

bool InitExecAsync(napi_env env) {
    auto env_data = std::make_shared<EnvData>();
    napi_value tsfn_name;
    napi_create_string_utf8(env, "jq-node-bindings", NAPI_AUTO_LENGTH, &tsfn_name);
    if (napi_create_threadsafe_function(env, nullptr, nullptr, tsfn_name, 0, 1, nullptr, nullptr,
                                        nullptr, CompleteOnJsThread, &env_data->tsfn) != napi_ok) {
        napi_throw_error(env, nullptr, "Failed to create the jq completion queue");
        return false;
    }
    napi_unref_threadsafe_function(env, env_data->tsfn);
    // Cleanup hooks run in reverse order of registration, so this one runs before Node frees the
    // thread-safe function registered above.
    napi_add_env_cleanup_hook(env, [](void* arg) {
        auto* data = static_cast<std::shared_ptr<EnvData>*>(arg);
        {
            std::lock_guard<std::mutex> guard((*data)->mutex);
            (*data)->closed = true;
        }
        delete data;
    }, new std::shared_ptr<EnvData>(env_data));
    napi_set_instance_data(env, new std::shared_ptr<EnvData>(env_data),
        [](napi_env, void* data, void*) { delete static_cast<std::shared_ptr<EnvData>*>(data); }, nullptr);
    return true;
}

namespace {

/* Reads the input and the optional timeout, then queues the work. Takes ownership of work. */
napi_value Submit(napi_env env, AsyncWork* work, napi_value json_arg, napi_value timeout_arg) {
    work->json = FromNapiString(env, json_arg);
    if (work->json == "") {
        delete work;
        napi_throw_error(env, nullptr, "Invalid JSON input");
        return nullptr;
    }
    if (timeout_arg != nullptr) {
        napi_valuetype valuetype;
        if (napi_typeof(env, timeout_arg, &valuetype) != napi_ok ||
            (valuetype == napi_number && napi_get_value_uint32(env, timeout_arg, &work->timeout_sec) != napi_ok)) {
            delete work;
            napi_throw_error(env, nullptr, "Invalid timeout_sec input");
            return nullptr;
        }
    }

    std::shared_ptr<EnvData>* env_data;
    if (napi_get_instance_data(env, reinterpret_cast<void**>(&env_data)) != napi_ok || env_data == nullptr) {
        delete work;
        napi_throw_error(env, nullptr, "jq-node-bindings is not initialized");
        return nullptr;
    }
    work->env_data = *env_data;
    napi_value promise;
    napi_create_promise(env, &work->deferred, &promise);
    if ((*env_data)->pending++ == 0) {
        // Calls are in flight: keep the process alive until they complete.
        napi_ref_threadsafe_function(env, (*env_data)->tsfn);
    }
    jq_threads()->push(work);
    return promise;
}

}  // namespace

napi_value ExecAsync(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 2) {
        napi_throw_type_error(env, nullptr, "Wrong number of arguments. Expected 2.");
        return nullptr;
    }

    AsyncWork* work = new AsyncWork();
    std::string filter = FromNapiString(env, args[1]);
    if (filter == "") {
        delete work;
        napi_throw_error(env, nullptr, "Invalid filter input");
        return nullptr;
    }
    work->filters.push_back(std::move(filter));
    return Submit(env, work, args[0], argc > 2 ? args[2] : nullptr);
}

napi_value ExecAsyncMany(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 2) {
        napi_throw_type_error(env, nullptr, "Wrong number of arguments. Expected 2.");
        return nullptr;
    }
    bool is_array = false;
    uint32_t count = 0;
    if (napi_is_array(env, args[1], &is_array) != napi_ok || !is_array ||
        napi_get_array_length(env, args[1], &count) != napi_ok) {
        napi_throw_type_error(env, nullptr, "filters must be an array of strings");
        return nullptr;
    }

    AsyncWork* work = new AsyncWork();
    work->many = true;
    work->filters.reserve(count);
    for (uint32_t i = 0; i < count; i++) {
        napi_value element;
        napi_valuetype valuetype;
        if (napi_get_element(env, args[1], i, &element) != napi_ok ||
            napi_typeof(env, element, &valuetype) != napi_ok || valuetype != napi_string) {
            delete work;
            napi_throw_type_error(env, nullptr, "filters must be an array of strings");
            return nullptr;
        }
        // An empty filter fails in its own slot, like execAsync("") rejects.
        work->filters.push_back(FromNapiString(env, element));
    }
    return Submit(env, work, args[0], argc > 2 ? args[2] : nullptr);
}
