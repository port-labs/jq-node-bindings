#include <algorithm>

#include "src/binding.h"
#include "src/exec_async.h"
#include "src/napi_convert.h"
#include "src/program_cache.h"
#include "oniguruma.h"

static size_t validate_cache_size(size_t requested_size) {
    size_t min_size = jq_thread_count();
    size_t new_size = std::max(requested_size, min_size);
    if(requested_size < min_size){
        return min_size;
    }
    return new_size;
}

napi_value ExecSync(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2];
    napi_status status;
    status=napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    CheckNapiStatus(env,status,"Error loading info");

    if (argc < 2) {
        napi_throw_type_error(env, nullptr, "Wrong number of arguments. Expected 2.");
        return nullptr;
    }

    std::string json = FromNapiString(env, args[0]);
    if(json == ""){
        napi_throw_error(env, nullptr, "Invalid JSON input");
        return nullptr;
    }
    std::string filter = FromNapiString(env, args[1]);
    if(filter == ""){
        napi_throw_error(env, nullptr, "Invalid filter input");
        return nullptr;
    }

    ProgramCache::Entry* entry;
    std::string compile_err;
    jq_state* jq = program_cache().acquire(filter, &entry, compile_err);
    if (jq == nullptr) {
        napi_throw_error(env, nullptr, compile_err.c_str());
        return nullptr;
    }

    jv input = jv_parse_sized(json.c_str(), json.size());
    if (!jv_is_valid(input)) {
        jv_free(input);
        program_cache().release(entry, jq);
        napi_throw_error(env, nullptr, "Invalid JSON input");
        return nullptr;
    }

    jq_set_input_cb(jq, NULL, NULL);
    jq_start(jq, input, 0);
    jv result = jq_next(jq, default_timeout_sec);

    napi_value ret;
    napi_create_object(env, &ret);
    std::string err_msg_conversion;
    bool success = jv_object_to_napi("value",env,result,ret,err_msg_conversion);
    jv_free(result);
    program_cache().release(entry, jq);
    if(!success){
        napi_throw_error(env, nullptr, err_msg_conversion.c_str());
        return nullptr;
    }
    return ret;
}

napi_value SetCacheSize(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    int64_t new_size;

    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    napi_status status;
    if (argc < 1) {
        napi_throw_type_error(env, nullptr, "Wrong number of arguments");
        return nullptr;
    }

    status=napi_get_value_int64(env, args[0], &new_size);
    if(!CheckNapiStatus(env,status,"error loading int64")){
        return nullptr;
    }
    if (new_size <= 0) {
        napi_throw_error(env, nullptr, "Cache size must be positive");
        return nullptr;
    }

    const size_t budget = validate_cache_size(static_cast<size_t>(new_size));
    program_cache().resize(budget);

    napi_value result;
    napi_create_int64(env, budget, &result);
    return result;
}

napi_value GetStats(napi_env env, napi_callback_info info) {
    ProgramCache::Stats s = program_cache().get_stats();
    napi_value result;
    napi_create_object(env, &result);
    const std::pair<const char*, size_t> fields[] = {
        {"hits", s.hits}, {"compiles", s.compiles}, {"compileErrors", s.compile_errors},
        {"errorHits", s.error_hits}, {"evictions", s.evictions}, {"programs", s.programs},
        {"idlePrograms", s.idle_programs}, {"filters", s.filters}, {"budget", s.budget},
    };
    for (const auto& f : fields) {
        napi_value v;
        napi_create_double(env, static_cast<double>(f.second), &v);
        napi_set_named_property(env, result, f.first, v);
    }
    return result;
}

napi_value Init(napi_env env, napi_value exports) {
    napi_value exec_sync, exec_async, exec_async_many, cache_size_fn, stats_fn;

    // jq never calls onig_initialize, so oniguruma initializes itself on the first regex
    // compile without a lock. Threads compiling their first regex at the same time corrupt
    // the heap. Initialize it here, before any jq call can run. Init runs per Worker too;
    // the function-local static runs the init once even when two Workers load at once.
    // No onig_end: Node never unloads addons, so it would only run at exit, possibly while
    // jq threads still compile regexes.
    static const int onig_status = [] {
        OnigEncoding encodings[] = {ONIG_ENCODING_UTF8};
        return onig_initialize(encodings, 1);
    }();
    if (onig_status != ONIG_NORMAL) {
        napi_throw_error(env, nullptr, "Failed to initialize oniguruma");
        return nullptr;
    }

    if (!InitExecAsync(env)) {
        return nullptr;
    }

    // At most one call per jq thread plus the main thread runs a filter at once.
    program_cache().set_per_filter_idle_cap(jq_thread_count() + 1);

    napi_create_function(env, "execSync", NAPI_AUTO_LENGTH, ExecSync, nullptr, &exec_sync);
    napi_create_function(env, "execAsync", NAPI_AUTO_LENGTH, ExecAsync, nullptr, &exec_async);
    napi_create_function(env, "execAsyncMany", NAPI_AUTO_LENGTH, ExecAsyncMany, nullptr, &exec_async_many);
    napi_create_function(env, "setCacheSize", NAPI_AUTO_LENGTH, SetCacheSize, nullptr, &cache_size_fn);
    napi_create_function(env, "getStats", NAPI_AUTO_LENGTH, GetStats, nullptr, &stats_fn);
    napi_set_named_property(env, exports, "execSync", exec_sync);
    napi_set_named_property(env, exports, "execAsync", exec_async);
    napi_set_named_property(env, exports, "execAsyncMany", exec_async_many);
    napi_set_named_property(env, exports, "setCacheSize", cache_size_fn);
    napi_set_named_property(env, exports, "getStats", stats_fn);
    return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, Init)
