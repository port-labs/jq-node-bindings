#ifndef SRC_BINDING_H_
#define SRC_BINDING_H_

#include <napi.h> 

extern "C" {
    #include "jq.h"
}

#include <string>

// Seconds a jq call may run before it is stopped, unless execAsync gets its own timeout.
constexpr unsigned int default_timeout_sec = 5;

#endif 
