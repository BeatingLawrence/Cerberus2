#include "systimer.h"

#if defined(LINUX_SYSTEM)
#include <cerrno>
#include <cstring>
#include <cstdint>
#include <signal.h>
#include <time.h>

#include "src/cerberus.h"

using namespace crb::time;

struct SysTimer::NativeCallback
{
    static void notify(sigval val)
    {
        auto* timer = static_cast<SysTimer*>(val.sival_ptr);
        timer->m_running = false;
        timer->m_callback(timer->m_ctx);
    }
};

namespace
{
uint64_t toNs(const crb::TimeFrame& time)
{
    return time.toMicroseconds() * 1000u;
}

uint64_t toNs(const timespec& ts)
{
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

timespec fromNs(uint64_t ns)
{
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(ns % 1000000000ull);
    return ts;
}

timer_t toNativeTimerId(std::uintptr_t id)
{
    return reinterpret_cast<timer_t>(id);
}

std::uintptr_t fromNativeTimerId(timer_t id)
{
    return reinterpret_cast<std::uintptr_t>(id);
}
}  // namespace

//=============================================================================
void SysTimer::defaultTimeoutCallback(void *ctx)
{
    (void)ctx;
    // noop
}
//=============================================================================
bool SysTimer::ensureTimer()
{
    if (m_timerCreated) return true;

    sigevent event{};

    event.sigev_notify          = SIGEV_THREAD;
    event.sigev_notify_function = &NativeCallback::notify;
    event.sigev_value.sival_ptr = this;

    timer_t timerId = 0;
    if (timer_create(CLOCK_MONOTONIC, &event, &timerId) == -1)
    {
        logDebug("error in timer_create: %s", strerror(errno));
        m_failed = true;
        return false;
    }

    m_timerId = fromNativeTimerId(timerId);
    m_timerCreated = true;
    return true;
}
//=============================================================================
SysTimer::SysTimer()
    : m_callback(&defaultTimeoutCallback),
      m_ctx(nullptr),
      m_running(false),
      m_timerId(0),
      m_timerCreated(false),
      m_failed(false),
      m_periodic(false),
      m_time(),
      m_periodNs(0),
      m_nextDeadlineNs(0),
      m_deadlineArmed(false),
      m_overrun(false)
{
}
//=============================================================================
SysTimer::~SysTimer()
{
    if (!m_timerCreated) return;
    if (timer_delete(toNativeTimerId(m_timerId)) == -1)
    {
        logDebug("error in timer_delete: %s", strerror(errno));
    }
}
//=============================================================================
SysTimer::SysTimer(const TimeFrame &time, bool periodic)
    : m_callback(&defaultTimeoutCallback),
      m_ctx(nullptr),
      m_running(false),
      m_timerId(0),
      m_timerCreated(false),
      m_failed(false),
      m_periodic(periodic),
      m_time(time),
      m_periodNs(toNs(time)),
      m_nextDeadlineNs(0),
      m_deadlineArmed(false),
      m_overrun(false)
{
}
//=============================================================================
void SysTimer::setTime(const TimeFrame &time)
{
    m_time = time;
    m_periodNs = toNs(time);
    m_deadlineArmed = false;
    m_overrun = false;
}
//=============================================================================
void SysTimer::start()
{
    if (!ensureTimer()) return;

    itimerspec spec{};
    auto split            = m_time.splittedTime();
    spec.it_value.tv_nsec = split.nanoseconds;
    spec.it_value.tv_sec  = split.seconds;

    if (m_periodic)
    {
        spec.it_interval.tv_nsec = spec.it_value.tv_nsec;
        spec.it_interval.tv_sec  = spec.it_value.tv_sec;
    }

    if (timer_settime(toNativeTimerId(m_timerId), 0, &spec, nullptr) == -1)
    {
        logDebug("error in timer_settime: %s", strerror(errno));
        m_failed = true;
    }
    else
    {
        m_running = true;
    }
}
//=============================================================================
void SysTimer::stop()
{
    if (!m_timerCreated)
    {
        m_running = false;
        return;
    }

    itimerspec spec{};

    if (timer_settime(toNativeTimerId(m_timerId), 0, &spec, nullptr) == -1)
    {
        logDebug("error in timer_settime: %s", strerror(errno));
        m_failed = true;
    }
    else
    {
        m_running = false;
    }
}
//=============================================================================
void SysTimer::reset()
{
    stop();
    start();
}
//=============================================================================
void SysTimer::startDeadline()
{
    if (m_periodNs == 0)
    {
        m_deadlineArmed = false;
        m_overrun = false;
        return;
    }

    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
    {
        logDebug("error in clock_gettime: %s", strerror(errno));
        m_failed = true;
        m_deadlineArmed = false;
        m_overrun = false;
        return;
    }

    m_nextDeadlineNs = toNs(now) + m_periodNs;
    m_deadlineArmed = true;
    m_overrun = false;
}
//=============================================================================
bool SysTimer::waitDeadline()
{
    if (m_periodNs == 0)
    {
        m_overrun = false;
        return m_overrun;
    }

    if (!m_deadlineArmed) startDeadline();
    if (!m_deadlineArmed) return m_overrun;

    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
    {
        logDebug("error in clock_gettime: %s", strerror(errno));
        m_failed = true;
        m_overrun = false;
        return m_overrun;
    }

    const uint64_t nowNs = toNs(now);
    uint64_t deadlineNs = m_nextDeadlineNs;

    m_overrun = (nowNs >= deadlineNs);

    if (!m_overrun)
    {
        const timespec deadlineTs = fromNs(deadlineNs);
        int ret = 0;
        do
        {
            ret = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadlineTs, nullptr);
        } while (ret == EINTR);

        if (ret != 0)
        {
            logDebug("error in clock_nanosleep: %s", strerror(ret));
            m_failed = true;
        }
    }

    do
    {
        deadlineNs += m_periodNs;
    } while (deadlineNs <= nowNs);

    m_nextDeadlineNs = deadlineNs;
    return m_overrun;
}
//=============================================================================
bool SysTimer::isRunning() { return m_running; }
//=============================================================================
bool SysTimer::isFailed() { return m_failed; }
//=============================================================================
bool SysTimer::isOverrun() const { return m_overrun; }
//=============================================================================
void SysTimer::provideTimeoutCallback(timerCallback callback, void *ctx)
{
    m_callback = callback ? callback : &defaultTimeoutCallback;
    m_ctx = ctx;
}
//=============================================================================
#else
#include "src/cerberus.h"

#include <chrono>
#include <thread>

using namespace crb::time;

namespace
{
uint64_t toNs(const crb::TimeFrame& time)
{
    return time.toMicroseconds() * 1000u;
}

uint64_t steadyNowNs()
{
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

std::chrono::steady_clock::time_point steadyTimePoint(uint64_t ns)
{
    using namespace std::chrono;
    return steady_clock::time_point(
        duration_cast<steady_clock::duration>(nanoseconds(static_cast<int64_t>(ns))));
}
}  // namespace

//=============================================================================
void SysTimer::defaultTimeoutCallback(void *ctx)
{
    (void)ctx;
    // noop
}
//=============================================================================
bool SysTimer::ensureTimer()
{
    m_timerCreated = true;
    return true;
}
//=============================================================================
SysTimer::SysTimer()
    : m_callback(&defaultTimeoutCallback),
      m_ctx(nullptr),
      m_running(false),
      m_timerId(0),
      m_timerCreated(false),
      m_failed(false),
      m_periodic(false),
      m_time(),
      m_periodNs(0),
      m_nextDeadlineNs(0),
      m_deadlineArmed(false),
      m_overrun(false)
{
}
//=============================================================================
SysTimer::~SysTimer() {}
//=============================================================================
SysTimer::SysTimer(const TimeFrame &time, bool periodic)
    : m_callback(&defaultTimeoutCallback),
      m_ctx(nullptr),
      m_running(false),
      m_timerId(0),
      m_timerCreated(false),
      m_failed(false),
      m_periodic(periodic),
      m_time(time),
      m_periodNs(toNs(time)),
      m_nextDeadlineNs(0),
      m_deadlineArmed(false),
      m_overrun(false)
{
}
//=============================================================================
void SysTimer::setTime(const TimeFrame &time)
{
    m_time = time;
    m_periodNs = toNs(time);
    m_deadlineArmed = false;
    m_overrun = false;
}
//=============================================================================
void SysTimer::start()
{
    if (!ensureTimer() || m_periodNs == 0) return;

    m_running = true;
    std::thread([this]() {
        do
        {
            std::this_thread::sleep_for(std::chrono::nanoseconds(m_periodNs));
            if (!m_running.load()) break;
            m_callback(m_ctx);
            if (!m_periodic) m_running = false;
        } while (m_running.load() && m_periodic);
    }).detach();
}
//=============================================================================
void SysTimer::stop() { m_running = false; }
//=============================================================================
void SysTimer::reset()
{
    stop();
    start();
}
//=============================================================================
void SysTimer::startDeadline()
{
    if (m_periodNs == 0)
    {
        m_deadlineArmed = false;
        m_overrun = false;
        return;
    }

    m_nextDeadlineNs = steadyNowNs() + m_periodNs;
    m_deadlineArmed = true;
    m_overrun = false;
}
//=============================================================================
bool SysTimer::waitDeadline()
{
    if (m_periodNs == 0)
    {
        m_overrun = false;
        return m_overrun;
    }

    if (!m_deadlineArmed) startDeadline();
    if (!m_deadlineArmed) return m_overrun;

    const uint64_t nowNs = steadyNowNs();
    m_overrun = nowNs >= m_nextDeadlineNs;

    if (!m_overrun)
        std::this_thread::sleep_until(steadyTimePoint(m_nextDeadlineNs));

    do
    {
        m_nextDeadlineNs += m_periodNs;
    } while (m_nextDeadlineNs <= steadyNowNs());

    return m_overrun;
}
//=============================================================================
bool SysTimer::isRunning() { return m_running; }
//=============================================================================
bool SysTimer::isFailed() { return m_failed; }
//=============================================================================
bool SysTimer::isOverrun() const { return m_overrun; }
//=============================================================================
void SysTimer::provideTimeoutCallback(timerCallback callback, void *ctx)
{
    m_callback = callback ? callback : &defaultTimeoutCallback;
    m_ctx = ctx;
}
//=============================================================================
#endif
