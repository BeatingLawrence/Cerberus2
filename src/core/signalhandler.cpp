#include "signalhandler.h"

#ifndef WINDOWS_SYSTEM
#include <cerrno>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#ifdef APPLE_SYSTEM
#include <fcntl.h>
#include <sys/event.h>
#include <unistd.h>
#endif

#include "../cerberus.h"
#include "../log.h"
#include "../message/message.h"

using namespace crb;
using namespace crb::core;

#ifdef APPLE_SYSTEM
namespace
{
// EVFILT_SIGNAL reports process signals independently of normal delivery.
// A no-op action lets the receiving thread consume them without terminating
// the process; unlike SIG_IGN, this also preserves waitpid() for SIGCHLD.
void receiveSignal(int) {}
}  // namespace
#endif

#ifndef WINDOWS_SYSTEM
namespace
{
//=============================================================================
void fillTerminationSignalSet(sigset_t& set)
{
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGHUP);
    sigaddset(&set, SIGQUIT);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    sigaddset(&set, SIGCHLD);
}
//=============================================================================
const char* signalName(int signo)
{
    switch (signo)
    {
        case SIGINT:
            return "SIGINT";
        case SIGTERM:
            return "SIGTERM";
        case SIGHUP:
            return "SIGHUP";
        case SIGQUIT:
            return "SIGQUIT";
        case SIGUSR1:
            return "SIGUSR1";
        case SIGUSR2:
            return "SIGUSR2";
        case SIGCHLD:
            return "SIGCHLD";
        default:
            return "UNKNOWN";
    }
}
}  // namespace
#endif

//=============================================================================
void crb::core::maskTerminationSignalsForCurrentThread()
{
#ifndef WINDOWS_SYSTEM
#ifndef APPLE_SYSTEM
    sigset_t set;
    fillTerminationSignalSet(set);
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
#endif
    // macOS uses normal no-op signal delivery plus EVFILT_SIGNAL notifications.
    // Blocking every framework thread would strand pending signals on Darwin.
#endif
}

//=============================================================================
struct SignalHandler::Impl
{
#ifndef WINDOWS_SYSTEM
    sigset_t signalSet{};
#endif
#ifdef APPLE_SYSTEM
    int kqueue = -1;
    sigset_t initialSignals{};
    sigset_t installedActions{};
    struct sigaction previousActions[NSIG]{};
#endif
};

//=============================================================================
SignalHandler::SignalHandler()
    : crb::Thread(crb::TP_Trigger),
      m_impl(std::make_unique<Impl>())
{
    setThreadName("signalhandler");

#ifndef WINDOWS_SYSTEM
    fillTerminationSignalSet(m_impl->signalSet);
#endif
#ifdef APPLE_SYSTEM
    sigemptyset(&m_impl->initialSignals);
    sigemptyset(&m_impl->installedActions);
    sigset_t callerMask;
    int error = pthread_sigmask(SIG_BLOCK, &m_impl->signalSet, &callerMask);
    const bool maskSaved = error == 0;
    if (!error)
    {
        m_impl->kqueue = kqueue();
        if (m_impl->kqueue < 0) error = errno;
    }
    if (!error && fcntl(m_impl->kqueue, F_SETFD, FD_CLOEXEC) == -1) error = errno;
    if (!error)
    {
        struct kevent changes[NSIG];
        int count = 0;
        for (int signo = 1; signo < NSIG; ++signo)
        {
            if (sigismember(&m_impl->signalSet, signo) != 1) continue;
            EV_SET(&changes[count], signo, EVFILT_SIGNAL, EV_ADD | EV_CLEAR, 0, 0, nullptr);
            ++count;
        }
        if (kevent(m_impl->kqueue, changes, count, nullptr, 0, nullptr) == -1) error = errno;
    }
    if (!error)
    {
        struct sigaction action{};
        action.sa_handler = receiveSignal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART;
        for (int signo = 1; signo < NSIG; ++signo)
        {
            if (sigismember(&m_impl->signalSet, signo) != 1) continue;
            if (sigaction(signo, &action, &m_impl->previousActions[signo]) != 0)
            {
                error = errno;
                break;
            }
            sigaddset(&m_impl->installedActions, signo);
        }
    }
    if (!error)
    {
        // Darwin pending signals belong to individual threads. Preserve those
        // pending on the initializing thread, including signals which predate
        // kqueue registration, then let its no-op handlers consume them.
        if (sigpending(&m_impl->initialSignals) != 0) error = errno;
        struct kevent initialEvents[NSIG];
        const timespec pollTimeout{};
        const int count = error ? -1 : kevent(m_impl->kqueue, nullptr, 0, initialEvents, NSIG, &pollTimeout);
        if (count < 0 && !error) error = errno;
        for (int i = 0; i < count; ++i)
        {
            if (initialEvents[i].flags & EV_ERROR)
            {
                error = static_cast<int>(initialEvents[i].data);
                break;
            }
            sigaddset(&m_impl->initialSignals, static_cast<int>(initialEvents[i].ident));
        }
        if (!error)
        {
            sigset_t previousMask;
            error = pthread_sigmask(SIG_UNBLOCK, &m_impl->signalSet, &previousMask);
            if (!error) error = pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
        }
    }
    if (!error) error = pthread_sigmask(SIG_SETMASK, &callerMask, nullptr);
    if (error)
    {
        // The base Thread already owns a paused native thread. Stop it before
        // unwinding construction, then release partially configured resources.
        join(true);
        restoreSignalActions();
        if (m_impl->kqueue >= 0) ::close(m_impl->kqueue);
        m_impl->kqueue = -1;
        if (maskSaved) pthread_sigmask(SIG_SETMASK, &callerMask, nullptr);
        throw cSystemExc("SignalHandler kqueue setup failed: %s", strerror(error));
    }
#endif
}
//=============================================================================
SignalHandler::~SignalHandler()
{
#ifdef APPLE_SYSTEM
    join(true);
    restoreSignalActions();
    if (m_impl->kqueue >= 0) ::close(m_impl->kqueue);
    m_impl->kqueue = -1;
#endif
}
//=============================================================================
void SignalHandler::warmUp()
{
    Thread::warmUp();
#ifdef APPLE_SYSTEM
    // Normal delivery consumes signals, while kevent supplies the bounded wait.
    // Unblock here even if the initializing application had these signals masked.
    const int error = pthread_sigmask(SIG_UNBLOCK, &m_impl->signalSet, nullptr);
    if (error) throw cSystemExc("SignalHandler signal unmask failed: %s", strerror(error));
#endif
}
//=============================================================================
void SignalHandler::restoreSignalActions()
{
#ifdef APPLE_SYSTEM
    if (!m_impl) return;
    for (int signo = 1; signo < NSIG; ++signo)
        if (sigismember(&m_impl->installedActions, signo) == 1)
            sigaction(signo, &m_impl->previousActions[signo], nullptr);
    sigemptyset(&m_impl->installedActions);
#endif
}
//=============================================================================
int SignalHandler::tick()
{
#ifdef WINDOWS_SYSTEM
    crb::Thread::sleep(crb::TimeFrame(100, crb::TimeFrame::U_MilliSecond));
    return 0;
#else
    int signo = 0;
    const timespec waitTimeout{0, 100000000};  // Bound shutdown latency while waiting for signals.
#ifdef APPLE_SYSTEM
    int ret = 0;
    for (int pending = 1; pending < NSIG; ++pending)
    {
        if (sigismember(&m_impl->signalSet, pending) != 1 ||
            sigismember(&m_impl->initialSignals, pending) != 1)
            continue;
        sigdelset(&m_impl->initialSignals, pending);
        ret = pending;
        break;
    }
    if (ret == 0)
    {
        struct kevent event;
        ret = kevent(m_impl->kqueue, nullptr, 0, &event, 1, &waitTimeout);
        if (ret > 0)
        {
            if (event.flags & EV_ERROR)
            {
                errno = static_cast<int>(event.data);
                ret = -1;
            }
            else ret = static_cast<int>(event.ident);
        }
    }
    if (ret == 0)
    {
        reschedule();
        return 0;
    }
#else
    const int ret = sigtimedwait(&m_impl->signalSet, nullptr, &waitTimeout);
#endif
    if (ret < 0)
    {
        if (errno == EAGAIN || errno == EINTR)
        {
            reschedule();
            return 0;
        }

#ifdef APPLE_SYSTEM
        tlogWarning("SignalHandler: kqueue signal wait failed: %d", errno);
#else
        tlogWarning("SignalHandler: sigtimedwait failed: %d", errno);
#endif
        crb::Thread::sleep(crb::TimeFrame(10, crb::TimeFrame::U_MilliSecond));
        reschedule();
        return 0;
    }

    signo = ret;
    tlogInfo("SignalHandler: received %s (%d)", signalName(signo), signo);
    dispatchSignal(signo);
    return 0;
#endif
}
//=============================================================================
void SignalHandler::dispatchSignal(int signo)
{
#ifdef WINDOWS_SYSTEM
    (void)signo;
#else
    switch (signo)
    {
        case SIGCHLD:
        {
            int status = 0;
            pid_t pid = 0;

            while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
            {
                tlogInfo("SignalHandler: reaped child pid=%ld status=%d",
                         (long)pid,
                         status);
            }

            reschedule();
            break;
        }

        case SIGINT:
        case SIGTERM:
        case SIGHUP:
        case SIGQUIT:
        case SIGUSR1:
        case SIGUSR2:
        {
            auto msg = crb::Message::create(CRB_MESSAGE_TERM_ID);
            crb::OpRes r = broadcast(msg, 0);
            if (r != crb::OR_OK && r != crb::OR_NotFound)
                tlogWarning("SignalHandler: termination dispatch failed: %s", r.toStr().c_str());
            break;
        }

        default:
            break;
    }
#endif
}
//=============================================================================
