#include "src/exec_async.h"

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <stdlib.h>
#include <thread>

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

struct AsyncWork {
    /* input */
    std::string json;
    std::string filter;
    unsigned int timeout_sec;
    /* promise */
    napi_deferred deferred;
    std::shared_ptr<EnvData> env_data;  // outlives the environment if a jq thread still holds the work
    /* output */
    bool is_undefined = false;
    std::string result;
    std::string error;
    bool success = false;
};

/* Runs on a jq thread. */
void RunJq(AsyncWork* work) {

    ProgramCache::Entry* entry;
    jq_state* jq = program_cache().acquire(work->filter, &entry, work->error);
    if (jq == nullptr) {
        work->success = false;
        return;
    }

    jv input = jv_parse_sized(work->json.c_str(), work->json.size());
    std::string().swap(work->json);
    if (!jv_is_valid(input)) {
        work->error = "Invalid JSON input";
        work->success = false;
        jv_free(input);
        program_cache().release(entry, jq);
        return;
    }
    jq_set_input_cb(jq, NULL, NULL);
    jq_start(jq, input, 0);

    // The result is serialized before the program goes back: its values may share memory with
    // the program's state, and jv reference counts are not thread-safe.
    jv result = jq_next(jq, work->timeout_sec);
    if(jv_get_kind(result) == JV_KIND_INVALID){
        jv msg = jv_invalid_get_msg(jv_copy(result));
        if (jv_get_kind(msg) == JV_KIND_STRING) {
            work->error = std::string("jq: error: ") + jv_string_value(msg);
            work->success=false;
        }else{
            work->is_undefined = true;
            work->success=true;
        }
        jv_free(msg);
        jv_free(result);
    }else{
        jv dump  = jv_dump_string(result, JV_PRINT_INVALID);
        if(jv_is_valid(dump)){
            work->result.assign(jv_string_value(dump), jv_string_length_bytes(jv_copy(dump)));
            work->success = true;
        }else{
            work->error = "failed to get result";
            work->success = false;
        }
        jv_free(dump);
    }
    program_cache().release(entry, jq);
}

/* Runs on the JS thread that called execAsync. */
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

    if (!work->success) {
        reject_with_error_message(env, work->deferred, work->error.empty() ? "Got error from async work" : work->error);
        delete work;
        return;
    }
    // Resolve with the JSON text and let JS parse it: JSON.parse builds the value much faster than
    // parsing it again into jq values and converting those one property at a time.
    napi_value ret;
    if (work->is_undefined) {
        napi_get_undefined(env, &ret);
    } else if (napi_create_string_utf8(env, work->result.data(), work->result.size(), &ret) != napi_ok) {
        reject_with_error_message(env, work->deferred, "error creating napi string");
        delete work;
        return;
    }
    napi_resolve_deferred(env, work->deferred, ret);
    delete work;
}

/* The addon's jq threads and their queue. Allocated once and never freed: the threads run until the
 * process exits, and destroying the mutex or queue at exit under them would crash. */
class JqThreads {
public:
    explicit JqThreads(size_t count) {
        for (size_t i = 0; i < count; i++) std::thread(&JqThreads::run, this).detach();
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

napi_value ExecAsync(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3];
    napi_value promise;

    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    if (argc < 2) {
        napi_throw_type_error(env, nullptr, "Wrong number of arguments. Expected 2.");
        return nullptr;
    }

    AsyncWork* work = new AsyncWork();
    work->json = FromNapiString(env, args[0]);
    if(work->json == ""){
        delete work;
        napi_throw_error(env, nullptr, "Invalid JSON input");
        return nullptr;
    }
    work->filter = FromNapiString(env, args[1]);
    if(work->filter == ""){
        delete work;
        napi_throw_error(env, nullptr, "Invalid filter input");
        return nullptr;
    }

    work->timeout_sec = default_timeout_sec;
    if(argc > 2){
      napi_valuetype valuetype;
      napi_status status = napi_typeof(env, args[2], &valuetype);
      if(status != napi_ok){
        delete work;
        napi_throw_error(env, nullptr, "Invalid timeout_sec input");
        return nullptr;
      }
      if(valuetype == napi_number){
        status = napi_get_value_uint32(env, args[2], &work->timeout_sec);
        if (status != napi_ok) {
          delete work;
          napi_throw_error(env, nullptr, "Invalid timeout_sec input");
          return nullptr;
        }
      }
    }

    std::shared_ptr<EnvData>* env_data;
    if (napi_get_instance_data(env, reinterpret_cast<void**>(&env_data)) != napi_ok || env_data == nullptr) {
        delete work;
        napi_throw_error(env, nullptr, "jq-node-bindings is not initialized");
        return nullptr;
    }
    work->env_data = *env_data;
    napi_create_promise(env, &work->deferred, &promise);
    if ((*env_data)->pending++ == 0) {
        // Calls are in flight: keep the process alive until they complete.
        napi_ref_threadsafe_function(env, (*env_data)->tsfn);
    }
    jq_threads()->push(work);
    return promise;
}
