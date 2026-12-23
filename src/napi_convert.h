#ifndef SRC_NAPI_CONVERT_H_
#define SRC_NAPI_CONVERT_H_

#include <string>

#include "src/binding.h"

/* Throws a JS error with message when status is not napi_ok. */
inline bool CheckNapiStatus(napi_env env, napi_status status, const char* message) {
    if (status != napi_ok) {
        napi_throw_error(env, nullptr, message);
        return false;
    }
    return true;
}

/* Reads a JS string as UTF-8. Returns "" (with a JS error thrown) on failure. */
std::string FromNapiString(napi_env env, napi_value value);

/* Sets ret[key] to actual converted to a JS value. On a jq error returns false with err_msg set. */
bool jv_object_to_napi(std::string key, napi_env env, jv actual, napi_value ret, std::string& err_msg);

/* Rejects the promise with an object { message }. */
void reject_with_error_message(napi_env env, napi_deferred deferred, std::string error_message);

#endif
