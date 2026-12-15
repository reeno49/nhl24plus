// SPDX-FileCopyrightText: Copyright 2026 nhlport
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/pgo_dump.h"

#ifdef NHLPORT_PGO_GEN
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include "common/logging/log.h"

extern "C" {
void __llvm_profile_set_filename(const char*);
int __llvm_profile_write_file(void);
}

namespace Common::Pgo {

static std::mutex write_mutex;
static std::string file_name; // the runtime keeps the pointer

void Write() {
    std::scoped_lock lk{write_mutex};
    const int result = __llvm_profile_write_file();
    LOG_INFO(Common, "nhlport PGO recording: counters written to {}, result {}", file_name, result);
}

void Start(const char* file) {
    file_name = file;
    __llvm_profile_set_filename(file_name.c_str());
    std::thread([] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds{60});
            Write();
        }
    }).detach();
}

} // namespace Common::Pgo
#endif
