#ifndef SRC_PROGRAM_CACHE_H_
#define SRC_PROGRAM_CACHE_H_

#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "src/binding.h"

/* A cache of compiled jq programs, several per filter.
 * A jq_state runs one call at a time. Each filter keeps a list of idle programs; a caller takes one
 * (or compiles a new one) and gives it back when done. A program in use is on no list, so only its
 * caller can touch it and no per-program lock is needed.
 * The budget counts programs. Only idle programs are freed, least recently used filter first. */
class ProgramCache {
public:
    struct Entry {
        std::string filter;
        std::vector<jq_state*> idle;
        size_t total = 0;  // idle + in use
        std::list<Entry*>::iterator lru_pos;
        // A filter that failed to compile keeps its error, so a bad filter in a mapping isn't
        // compiled again for every entity. It counts as one program against the budget.
        bool failed = false;
        std::string error;
    };

    struct Stats {
        size_t hits = 0;             // calls served by an idle program
        size_t compiles = 0;         // programs compiled
        size_t compile_errors = 0;   // compiles that failed
        size_t error_hits = 0;       // calls answered from a cached compile error
        size_t evictions = 0;        // idle programs and cached errors freed for the budget
        size_t programs = 0;
        size_t idle_programs = 0;
        size_t filters = 0;
        size_t budget = 0;
    };

    /* Returns an idle or newly compiled program for filter, or nullptr with err set. */
    jq_state* acquire(const std::string& filter, Entry** entry_out, std::string& err);

    /* Gives a program back. Frees it instead when the filter already has enough idle programs. */
    void release(Entry* entry, jq_state* jq);

    void resize(size_t budget);
    void set_per_filter_idle_cap(size_t cap);
    Stats get_stats();

private:
    std::mutex mutex;
    std::unordered_map<std::string, Entry*> entries;
    std::list<Entry*> lru;  // most recently used first
    size_t programs = 0;    // all live programs, idle and in use
    size_t idle_programs = 0;
    size_t cached_errors = 0;  // failed entries; each counts in programs
    size_t budget = 100;
    Stats stats;
    size_t per_filter_idle_cap = 5;

    void evict_idle(std::vector<jq_state*>& to_free);
};

/* The process-wide cache, shared by execSync, execAsync and every Worker. */
ProgramCache& program_cache();

#endif
