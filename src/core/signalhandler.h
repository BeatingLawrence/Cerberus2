#ifndef CERBERUS_CORE_SIGNALHANDLER_H
#define CERBERUS_CORE_SIGNALHANDLER_H

#include "../thread/thread.h"

#ifdef APPLE_SYSTEM
#include <signal.h>
#endif

namespace crb
{
    namespace core
    {
#if !defined(WINDOWS_SYSTEM) && !defined(_WIN32) && !defined(WIN32)
        void fillTerminationSignalSet(sigset_t& set);
        void maskTerminationSignalsForCurrentThread();
        const char* signalName(int signo);
#else
        inline void maskTerminationSignalsForCurrentThread() {}
#endif

        class SignalHandler : public crb::Thread
        {
           public:
            SignalHandler();
            ~SignalHandler() override;

           private:
            int tick() override;
            void dispatchSignal(int signo);

#if !defined(WINDOWS_SYSTEM) && !defined(_WIN32) && !defined(WIN32)
            sigset_t m_signalSet{};
#endif
#ifdef APPLE_SYSTEM
            void warmUp() override;
            void restoreSignalActions();

            int m_kqueue = -1;
            sigset_t m_initialSignals{};
            sigset_t m_installedActions{};
            struct sigaction m_previousActions[NSIG]{};
#endif
        };
    }  // namespace core
}  // namespace crb

#endif  // CERBERUS_CORE_SIGNALHANDLER_H
