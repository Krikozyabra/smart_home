#pragma once

#include <lbug.hpp>

namespace smart_home::ontology::detail {
inline lbug::main::SystemConfig ladybugConfig() {
    lbug::main::SystemConfig config;
#if defined(__aarch64__)
    // Raspberry Pi 4 kernels can have too little virtual address space for the SDK's 8 TiB mmap.
    config.maxDBSize = 16ULL << 30;
#endif
    config.bufferPoolSize = 64 * 1024 * 1024;
    config.maxNumThreads = 2;
    config.autoCheckpoint = false;
    config.forceCheckpointOnClose = true;
    config.throwOnWalReplayFailure = true;
    return config;
}
} // namespace smart_home::ontology::detail
