#ifndef CERBERUS_CORE_SIGNALHANDLER_H
#define CERBERUS_CORE_SIGNALHANDLER_H

#include <memory>

#include "../thread/thread.h"

namespace crb
{
    namespace core
    {
        void maskTerminationSignalsForCurrentThread();

        class SignalHandler : public crb::Thread
        {
           public:
            SignalHandler();
            ~SignalHandler() override;

           private:
            struct Impl;
            std::unique_ptr<Impl> m_impl;

            int tick() override;
            void warmUp() override;
            void dispatchSignal(int signo);
            void restoreSignalActions();
        };
    }  // namespace core
}  // namespace crb

#endif  // CERBERUS_CORE_SIGNALHANDLER_H
