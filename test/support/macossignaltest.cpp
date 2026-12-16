#include <core/signalhandler.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace crb;
using namespace crb::core;
using namespace std::chrono_literals;

namespace
{
class Inbox : public Recipient
{
   public:
    msg_ptr pop() { return next(TERMINATION_MSG_QUEUE); }
};

bool waitForTermination(Inbox& inbox)
{
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline)
    {
        auto message = inbox.pop();
        if (message) return message->id() == CRB_MESSAGE_TERM_ID;
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

bool isPending(int signo)
{
    sigset_t pending;
    return sigpending(&pending) != 0 || sigismember(&pending, signo) == 1;
}

bool processSignals()
{
    for (int repeat = 0; repeat < 2; ++repeat)
    {
        for (int signo : {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2})
        {
            // A termination notification pauses the existing TP_Trigger handler
            // on every platform. Exercise each shutdown request independently.
            Inbox inbox;
            SignalHandler handler;
            handler.setRecipient(&inbox, 0, TERMINATION_MSG_QUEUE);
            handler.start();
            if (kill(getpid(), signo) != 0 || !waitForTermination(inbox) || isPending(signo)) return false;
            std::this_thread::sleep_for(10ms);
            if (inbox.pop()) return false;  // queued kevents must not duplicate dispatch
            if (!handler.join(true).ok()) return false;
        }
    }
    return true;
}

bool earlySignal()
{
    sigset_t managed;
    fillTerminationSignalSet(managed);
    if (pthread_sigmask(SIG_BLOCK, &managed, nullptr) != 0) return false;
    if (kill(getpid(), SIGUSR1) != 0 || !isPending(SIGUSR1)) return false;
    Inbox inbox;
    SignalHandler handler;
    handler.setRecipient(&inbox, 0, TERMINATION_MSG_QUEUE);
    handler.start();
    if (!waitForTermination(inbox) || isPending(SIGUSR1)) return false;
    return handler.join(true).ok();
}

bool idleAndShutdown()
{
    {
        Inbox inbox;
        SignalHandler handler;
        handler.setRecipient(&inbox, 0, TERMINATION_MSG_QUEUE);
        handler.start();
        std::this_thread::sleep_for(250ms);  // idle timeouts must keep the loop alive
        if (kill(getpid(), SIGUSR1) != 0 || !waitForTermination(inbox)) return false;
        if (!handler.join(true).ok()) return false;
    }
    SignalHandler quiet;
    quiet.start();
    std::this_thread::sleep_for(20ms);
    const auto before = std::chrono::steady_clock::now();
    return quiet.join(true).ok() && std::chrono::steady_clock::now() - before < 1s;
}

bool reapChildren()
{
    SignalHandler handler;
    handler.start();
    const pid_t child = fork();
    if (child < 0) return false;
    if (child == 0) _exit(17);
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline)
    {
        siginfo_t status{};
        // Inspect without reaping: ECHILD proves SignalHandler did the waitpid.
        if (waitid(P_PID, child, &status, WEXITED | WNOHANG | WNOWAIT) != 0)
            return errno == ECHILD && handler.join(true).ok();
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

int descriptorCount()
{
    DIR* directory = opendir("/dev/fd");
    if (!directory) return -1;
    int count = 0;
    while (const auto* entry = readdir(directory))
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) ++count;
    closedir(directory);
    return count;
}

bool lifecycle()
{
    const int before = descriptorCount();
    if (before < 0) return false;
    struct sigaction originalAction;
    sigset_t originalMask;
    if (sigaction(SIGUSR1, nullptr, &originalAction) != 0 ||
        pthread_sigmask(SIG_SETMASK, nullptr, &originalMask) != 0) return false;
    for (int repeat = 0; repeat < 20; ++repeat)
    {
        {
            SignalHandler handler;
            if (descriptorCount() != before + 1) return false;
            // Destruction must also stop a thread which was never started.
        }
        struct sigaction restoredAction;
        sigset_t restoredMask;
        if (sigaction(SIGUSR1, nullptr, &restoredAction) != 0 ||
            pthread_sigmask(SIG_SETMASK, nullptr, &restoredMask) != 0) return false;
        if (restoredAction.sa_handler != originalAction.sa_handler ||
            restoredAction.sa_flags != originalAction.sa_flags) return false;
        for (int signo = 1; signo < NSIG; ++signo)
            if (sigismember(&restoredMask, signo) != sigismember(&originalMask, signo)) return false;
    }
    return descriptorCount() == before;
}
}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    bool passed = false;
    if (strcmp(argv[1], "signals") == 0) passed = processSignals();
    else if (strcmp(argv[1], "early") == 0) passed = earlySignal();
    else if (strcmp(argv[1], "idle") == 0) passed = idleAndShutdown();
    else if (strcmp(argv[1], "children") == 0) passed = reapChildren();
    else if (strcmp(argv[1], "lifecycle") == 0) passed = lifecycle();
    if (!passed) fprintf(stderr, "macOS signal probe failed: %s\n", argv[1]);
    return passed ? 0 : 1;
}
