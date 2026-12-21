#include "mutex.h"

#ifdef WINDOWS_SYSTEM
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <cstring>

#include "src/cerberus.h"
#include "src/exception/exception.h"

using namespace crb;

struct Mutex::Impl
{
    MutexType type;

#ifdef WINDOWS_SYSTEM
    void* handle;
#else
    pthread_mutex_t mutex;
#endif
};

//============================================================================
Mutex::Mutex(MutexType type)
    : m_impl(new Impl{type})
{
#ifdef WINDOWS_SYSTEM
    m_impl->handle = nullptr;

    switch (type)
    {
        case Simple:
        {
            auto lock = new SRWLOCK;
            InitializeSRWLock(lock);
            m_impl->handle = lock;
        }
        break;

        case Recursive:
        {
            auto lock = new CRITICAL_SECTION;
            InitializeCriticalSection(lock);
            m_impl->handle = lock;
        }
        break;
    }
#else
    pthread_mutexattr_t attr{};

    if (pthread_mutexattr_init(&attr))
    {
        delete m_impl;
        m_impl = nullptr;
        throw cSystemExc("pthread_mutexattr_init error");
    }

    int kind = 0;

    switch (type)
    {
        case Simple:
            kind = PTHREAD_MUTEX_ERRORCHECK;
            break;

        case Recursive:
            kind = PTHREAD_MUTEX_RECURSIVE;
            break;
    }

    if (pthread_mutexattr_settype(&attr, kind))
    {
        pthread_mutexattr_destroy(&attr);
        delete m_impl;
        m_impl = nullptr;
        throw cSystemExc("pthread_mutexattr_settype error");
    }

    auto ret = pthread_mutex_init(&m_impl->mutex, &attr);  // default parameters
    pthread_mutexattr_destroy(&attr);

    if (ret)
    {
        delete m_impl;
        m_impl = nullptr;
        throw cSystemExc("pthread_mutex_init error %s", strerror(ret));
    }
#endif
}
//============================================================================
Mutex::Mutex(Mutex &&other)
    : m_impl(other.m_impl)
{
    other.m_impl = nullptr;
}
//============================================================================
Mutex::~Mutex()
{
    if (!m_impl) return;
#ifdef WINDOWS_SYSTEM
    if (m_impl->type == Recursive)
    {
        DeleteCriticalSection(static_cast<CRITICAL_SECTION*>(m_impl->handle));
        delete static_cast<CRITICAL_SECTION*>(m_impl->handle);
    }
    else
    {
        delete static_cast<SRWLOCK*>(m_impl->handle);
    }
#else
    pthread_mutex_unlock(&m_impl->mutex);
    pthread_mutex_destroy(&m_impl->mutex);
#endif
    delete m_impl;
    m_impl = nullptr;
}
//============================================================================
void* Mutex::nativeHandle() const
{
    if (!m_impl) return nullptr;
#ifdef WINDOWS_SYSTEM
    return m_impl->handle;
#else
    return &m_impl->mutex;
#endif
}
//============================================================================
MutexType Mutex::nativeType() const { return m_impl ? m_impl->type : Simple; }
//============================================================================
bool Mutex::lock(bool block)
{
    if (!m_impl)
    {
        throw cIllegalStateExc("lock called on an invalid Mutex");
    }

#ifdef WINDOWS_SYSTEM
    if (m_impl->type == Recursive)
    {
        if (block)
        {
            EnterCriticalSection(static_cast<CRITICAL_SECTION*>(m_impl->handle));
            return true;
        }

        return TryEnterCriticalSection(static_cast<CRITICAL_SECTION*>(m_impl->handle)) != 0;
    }

    if (block)
    {
        AcquireSRWLockExclusive(static_cast<SRWLOCK*>(m_impl->handle));
        return true;
    }

    return TryAcquireSRWLockExclusive(static_cast<SRWLOCK*>(m_impl->handle)) != 0;
#else
    int ret = 0;

    if (block)
        ret = pthread_mutex_lock(&m_impl->mutex);
    else
        ret = pthread_mutex_trylock(&m_impl->mutex);

    if (ret)
    {
        if (!block && ret == EBUSY)
        {
            return false;
        }
#ifdef LINUX_SYSTEM
        else if (ret == EOWNERDEAD)
        {
            if (pthread_mutex_consistent(&m_impl->mutex))
            {
                throw cSystemExc("pthread_mutex_consistent error %s", strerror(ret));
            }

            logWarning("Mutex has been recovered from inconsistent state");
            return true;
        }
#endif
        throw cSystemExc("pthread_mutex_%s error %s", block ? "lock" : "trylock", strerror(ret));
    }

    return true;
#endif
}
//=============================================================================
void Mutex::unlock()
{
    if (!m_impl)
    {
        throw cIllegalStateExc("unlock called on an invalid Mutex");
    }

#ifdef WINDOWS_SYSTEM
    if (m_impl->type == Recursive)
        LeaveCriticalSection(static_cast<CRITICAL_SECTION*>(m_impl->handle));
    else
        ReleaseSRWLockExclusive(static_cast<SRWLOCK*>(m_impl->handle));
#else
    auto ret = pthread_mutex_unlock(&m_impl->mutex);

    if (ret)
    {
        throw cSystemExc("pthread_mutex_unlock error %s", strerror(ret));
    }
#endif
}
//=============================================================================
