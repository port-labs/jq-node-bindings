#include "src/program_cache.h"

#include <stdio.h>
#include <string.h>

namespace {

/* Collects a compile error from jq's error callback. */
struct err_data {
    char buf[4096];
};

void throw_err_cb(void* data, jv msg) {
  struct err_data *err_data = (struct err_data *)data;
  if (jv_get_kind(msg) != JV_KIND_STRING)
    msg = jv_dump_string(msg, JV_PRINT_INVALID);
  if (!strncmp(jv_string_value(msg), "jq: error", sizeof("jq: error") - 1))
    snprintf(err_data->buf, sizeof(err_data->buf), "jq: compile error%s", jv_string_value(msg) + strlen("jq: error"));
  if (strchr(err_data->buf, '\n'))
    *(strchr(err_data->buf, '\n')) = '\0';
  jv_free(msg);
}

/* jq reports compile errors through the error callback while the program compiles. After that the
 * program is shared through the cache, so its callback must not point at a caller's stack. */
void discard_err_cb(void*, jv msg) { jv_free(msg); }

}  // namespace

ProgramCache& program_cache() {
    // Never freed: jq threads may still use it while exit() runs static destructors.
    static ProgramCache* cache = new ProgramCache();
    return *cache;
}

jq_state* ProgramCache::acquire(const std::string& filter, Entry** entry_out, std::string& err) {
    Entry* entry;
    {
        std::lock_guard<std::mutex> guard(mutex);
        auto it = entries.find(filter);
        if (it == entries.end()) {
            entry = new Entry();
            entry->filter = filter;
            lru.push_front(entry);
            entry->lru_pos = lru.begin();
            entries.emplace(filter, entry);
        } else {
            entry = it->second;
            lru.splice(lru.begin(), lru, entry->lru_pos);
        }
        *entry_out = entry;
        if (entry->failed) {
            stats.error_hits++;
            err = entry->error;
            return nullptr;
        }
        if (!entry->idle.empty()) {
            stats.hits++;
            jq_state* jq = entry->idle.back();
            entry->idle.pop_back();
            idle_programs--;
            return jq;
        }
        // Count the program before compiling, so the entry isn't dropped meanwhile.
        entry->total++;
        programs++;
    }
    // Compile outside the lock: it is the slow part.
    struct err_data err_msg;
    err_msg.buf[0] = '\0';
    bool compile_failed = false;
    jq_state* jq = jq_init();
    if (jq == nullptr) {
        err = "Failed to initialize jq";
    } else {
        jq_set_error_cb(jq, throw_err_cb, &err_msg);
        if (!jq_compile(jq, filter.c_str())) {
            jq_teardown(&jq);
            compile_failed = true;
            err = err_msg.buf[0] ? err_msg.buf : "jq: compile error";
        } else {
            jq_set_error_cb(jq, discard_err_cb, nullptr);
        }
    }
    std::vector<jq_state*> to_free;
    {
        std::lock_guard<std::mutex> guard(mutex);
        stats.compiles++;
        if (jq != nullptr) return jq;
        entry->total--;
        if (compile_failed) stats.compile_errors++;
        if (compile_failed && !entry->failed && entry->total == 0) {
            // Keep the entry as the cached error; it already counts as one program.
            entry->failed = true;
            entry->error = err;
            cached_errors++;
            evict_idle(to_free);
        } else {
            programs--;
            if (entry->total == 0 && !entry->failed) {
                lru.erase(entry->lru_pos);
                entries.erase(entry->filter);
                delete entry;
            }
        }
    }
    for (jq_state* p : to_free) jq_teardown(&p);
    return nullptr;
}

void ProgramCache::release(Entry* entry, jq_state* jq) {
    std::vector<jq_state*> to_free;
    {
        std::lock_guard<std::mutex> guard(mutex);
        if (entry->idle.size() < per_filter_idle_cap) {
            entry->idle.push_back(jq);
            idle_programs++;
        } else {
            to_free.push_back(jq);
            entry->total--;
            programs--;
        }
        evict_idle(to_free);
    }
    for (jq_state* p : to_free) jq_teardown(&p);
}

void ProgramCache::resize(size_t budget_) {
    std::vector<jq_state*> to_free;
    {
        std::lock_guard<std::mutex> guard(mutex);
        budget = budget_;
        evict_idle(to_free);
    }
    for (jq_state* p : to_free) jq_teardown(&p);
}

void ProgramCache::set_per_filter_idle_cap(size_t cap) {
    std::lock_guard<std::mutex> guard(mutex);
    per_filter_idle_cap = cap;
}

ProgramCache::Stats ProgramCache::get_stats() {
    std::lock_guard<std::mutex> guard(mutex);
    Stats s = stats;
    s.programs = programs;
    s.idle_programs = idle_programs;
    s.filters = entries.size();
    s.budget = budget;
    return s;
}

/* Frees idle programs from the least recently used filters until the budget holds. Programs in use
 * are never freed here; they come back through release. Caller holds the lock. */
void ProgramCache::evict_idle(std::vector<jq_state*>& to_free) {
    auto it = lru.end();
    while (programs > budget && idle_programs + cached_errors > 0 && it != lru.begin()) {
        --it;
        Entry* entry = *it;
        while (programs > budget && !entry->idle.empty()) {
            to_free.push_back(entry->idle.back());
            entry->idle.pop_back();
            idle_programs--;
            entry->total--;
            programs--;
            stats.evictions++;
        }
        if (entry->failed) {
            // A cached error holds no program: drop it whole.
            cached_errors--;
            programs--;
            stats.evictions++;
            entry->failed = false;
        }
        if (entry->total == 0) {
            auto prev = it;
            ++it;  // erase invalidates the current position; step forward, the loop steps back
            lru.erase(prev);
            entries.erase(entry->filter);
            delete entry;
        }
    }
}
