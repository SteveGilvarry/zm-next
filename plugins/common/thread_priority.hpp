// Lets recording and live view go first when the processor is busy.
#pragma once

#if defined(__APPLE__)
#include <pthread/qos.h>
#elif defined(_WIN32)
#include <windows.h>
#else
#include <sys/resource.h>
#endif

namespace zm {

// Give the calling thread less of a busy processor than threads left alone. On an idle one
// it changes nothing. There is no way back without special rights, and on Linux threads
// started from this one inherit it. False if the system refused.
inline bool lower_thread_priority() {
#if defined(__APPLE__)
    return pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0) == 0;
#elif defined(_WIN32)
    return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST) != 0;
#else
    // On Linux this is the thread, not the process, whatever POSIX says.
    return setpriority(PRIO_PROCESS, 0, 19) == 0;
#endif
}

}  // namespace zm
