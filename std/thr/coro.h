#pragma once

#include "runable.h"

#include <std/sys/types.h>

namespace stl {
    class ObjPool;
    class IntrusiveList;

    struct Task;
    struct Mutex;
    struct Thread;
    struct CondVar;
    struct Semaphore;
    struct IoReactor;
    struct ThreadPool;
    struct Event;
    struct CoroExecutor;

    struct SpawnParams {
        size_t stackSize;
        void* stackPtr;
        Runable* runable;

        SpawnParams() noexcept;

        SpawnParams& setStackPtr(void* v) noexcept;
        SpawnParams& setStackSize(size_t v) noexcept;
        SpawnParams& setRunablePtr(Runable* v) noexcept;
        SpawnParams& setStack(void* v, size_t len) noexcept;
        SpawnParams& setStack(ObjPool* v, size_t len) noexcept;

        template <typename F>
        SpawnParams& setRunable(F f) {
            return setRunablePtr(makeRunablePtr(f));
        }
    };

    struct CoroExecutor {
        virtual void join() noexcept = 0;
        virtual void yield() noexcept = 0;
        virtual void spawnRun(SpawnParams params) = 0;
        virtual void parkWith(Runable&&, Task**) noexcept = 0;
        virtual void offloadRun(ThreadPool* pool, Runable&& work) = 0;

        virtual IoReactor* io() noexcept = 0;
        virtual ThreadPool* pool() noexcept = 0;

        virtual Event* createEvent(void* buf) = 0;
        virtual Thread* createThread(ObjPool* pool) = 0;
        virtual CondVar* createCondVar(ObjPool* pool) = 0;
        virtual Mutex* createSemaphoreImpl(ObjPool* pool, size_t initial) = 0;

        Mutex* createMutex(ObjPool* pool);
        Semaphore* createSemaphore(ObjPool* pool, size_t initial);

        virtual void* currentCoroId() const noexcept = 0;

        template <typename F>
        void spawn(F f) {
            spawnRun(SpawnParams().setRunable(f));
        }

        template <typename F>
        void offload(ThreadPool* pool, F f) {
            offloadRun(pool, makeRunable(f));
        }

        static CoroExecutor* create(ObjPool* pool, size_t threads);
    };

    // An executor that runs on the thread that ticks it. A window, a GL context
    // and every text backend are bound to the thread that created them, so a UI
    // cannot let a scheduler resume its fibers wherever it likes: this flavor
    // never runs anything by itself, `pollOnce` does, on the caller's thread.
    //
    // The reactor still owns a thread for the fds; it hands completed requests
    // back through a queue that pollOnce drains, so a fiber parked on IO resumes
    // on the window thread with no cross-thread hop in the user code.
    struct MainExecutor {
        // Waits up to `deadlineUs` for queued continuations (never past it), runs
        // everything queued so far on the calling thread and returns whether it
        // ran anything.
        virtual bool pollOnce(u64 deadlineUs) = 0;

        // The executor interface (spawn, yield, io) of the same object.
        virtual CoroExecutor* coro() noexcept = 0;

        static MainExecutor* create(ObjPool* pool);
    };
}
