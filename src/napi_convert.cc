#include "src/napi_convert.h"

std::string FromNapiString(napi_env env, napi_value value) {
    size_t str_size;
    napi_status status=napi_get_value_string_utf8(env, value, nullptr, 0, &str_size);
    if(!CheckNapiStatus(env,status,"error loading string lenth")){
        return "";
    }
    // Write straight into the string's buffer; napi also writes the terminating NUL at [size].
    std::string result(str_size, '\0');
    status=napi_get_value_string_utf8(env, value, &result[0], str_size + 1, &str_size);
    if(!CheckNapiStatus(env,status,"error loading string")){
        return "";
    }
    return result;
}

bool jv_object_to_napi(std::string key, napi_env env, jv actual, napi_value ret,std::string& err_msg) {
    jv_kind kind = jv_get_kind(actual);
    napi_value value;
    napi_status status = napi_invalid_arg;
    switch (kind) {
        case JV_KIND_INVALID: {
            jv msg = jv_invalid_get_msg(jv_copy(actual));

            if (jv_get_kind(msg) == JV_KIND_STRING) {
                err_msg = std::string("jq: error: ") + jv_string_value(msg);
                jv_free(msg);
                return false;
            }
            napi_get_undefined(env, &ret);
            return true;
        }
        case JV_KIND_NULL: {
            status=napi_get_null(env, &value);
            break;
        }
        case JV_KIND_TRUE: {
            status=napi_get_boolean(env, true, &value);
            break;
        }
        case JV_KIND_FALSE: {
            status=napi_get_boolean(env, false, &value);
            break;
        }
        case JV_KIND_NUMBER: {
            double num = jv_number_value(actual);
            status=napi_create_double(env, num, &value);
            break;
        }
        case JV_KIND_STRING: {
            status=napi_create_string_utf8(env, jv_string_value(actual), jv_string_length_bytes(jv_copy(actual)), &value);
            break;
        }
        case JV_KIND_ARRAY: {
            size_t arr_len = jv_array_length(jv_copy(actual));
            status=napi_create_array_with_length(env, arr_len, &value);

            for (size_t i = 0; i < arr_len; i++) {
                jv v = jv_array_get(jv_copy(actual), i);
                bool success = jv_object_to_napi(std::to_string(i), env, v, value,err_msg);
                if(!success){
                    jv_free(v);
                    return false;
                }
                jv_free(v);
            }
            break;
        }
        case JV_KIND_OBJECT: {
            status=napi_create_object(env, &value);

            int iter = jv_object_iter(actual);
            while (jv_object_iter_valid(actual, iter)) {

                jv obj_key = jv_object_iter_key(actual, iter);
                jv obj_value = jv_object_iter_value(actual, iter);

                std::string key_str(jv_string_value(obj_key), jv_string_length_bytes(jv_copy(obj_key)));
                bool success = jv_object_to_napi(key_str, env, obj_value, value,err_msg);
                if(!success){
                    jv_free(obj_key);
                    jv_free(obj_value);
                    return false;
                }

                jv_free(obj_key);
                jv_free(obj_value);

                iter = jv_object_iter_next(actual, iter);
            }
            break;
        }
    }
    if(status != napi_ok){
        err_msg = "error creating napi object";
        return false;
    }
    napi_value key_value;
    napi_create_string_utf8(env, key.data(), key.size(), &key_value);
    napi_set_property(env, ret, key_value, value);
    return true;
}

void reject_with_error_message(napi_env env, napi_deferred deferred, std::string error_message){
    napi_value error;
    napi_create_string_utf8(env, error_message.c_str(), NAPI_AUTO_LENGTH, &error);
    napi_value error_obj;
    napi_create_object(env, &error_obj);
    napi_set_named_property(env, error_obj, "message", error);
    napi_reject_deferred(env, deferred, error_obj);
}
