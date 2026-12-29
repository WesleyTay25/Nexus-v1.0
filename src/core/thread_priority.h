// Asks the operating system to run a thread on a fast core

#pragma once

#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

namespace Nexus::core{

    // Call it from the thread itself. macOS has no way to pin a thread to one core, the most we can do is ask for the highest priority
    // On other systems it does nothing for now
    inline void prefer_fast_core() noexcept {
    #if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    #endif
    }
}
