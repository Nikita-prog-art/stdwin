#include "coro.h"
#include "task.h"
#include "pool.h"

#include <std/lib/vector.h>
#include "mutex.h"
#include "guard.h"
#include "thread.h"
#include "context.h"
#include "cond_var.h"
#include "semaphore.h"
#include "event.h"
#include "io_reactor.h"

#include <std/sys/fd.h>
#include <std/sys/crt.h>
#include <std/mem/new.h>
#include <std/rng/pcg.h>
#include <std/lib/list.h>
#include <std/alg/defer.h>
#include <std/alg/range.h>
#include <std/sys/atomic.h>
#include <std/dbg/insist.h>
#include <std/ptr/scoped.h>
#include <std/alg/minmax.h>
#include <std/dbg/assert.h>
#include <std/alg/exchange.h>
#include <std/alg/destruct.h>
#include <std/mem/obj_pool.h>

#include <std/sys/plat.h>

#include <errno.h>
#include <time.h>

using namespace stl;

namespace {
    struct CoroExecutorImpl;

    struct ContImpl: public Task {
        CoroExecutorImpl* exec_;
        ScopedPtr<Context> ctx_;
        Context* workerCtx_;
        Runable* runable_;

        ContImpl(CoroExecutorImpl* exec, void* ctxBuf, SpawnParams params) noexcept;
        virtual ~ContImpl();

        void operator delete(void* p) noexcept {
            freeMemory(p);
        }

        void parkWith(Runable* afterSuspend) noexcept;

        void parkWith(Runable&& afterSuspend) noexcept {
            parkWith(&afterSuspend);
        }

        template <typename F>
        void park(F f) noexcept {
            parkWith(makeRunable(f));
        }

        void run() noexcept override;
        void reSchedule() noexcept;
    };

    struct alignas(max_align_t) HeapContImpl final: public ContImpl {
        void* operator new(size_t, size_t stackSize) {
            return allocateMemory(sizeof(HeapContImpl) + Context::implSize() + stackSize);
        }

        HeapContImpl(CoroExecutorImpl* exec, SpawnParams params) noexcept
            : ContImpl(exec, (char*)(this + 1), params.setStackPtr((char*)(this + 1) + Context::implSize()))
        {
        }
    };

    struct alignas(max_align_t) ExtStackContImpl final: public ContImpl {
        void* operator new(size_t sz) {
            return allocateMemory(sz + Context::implSize());
        }

        ExtStackContImpl(CoroExecutorImpl* exec, SpawnParams params) noexcept
            : ContImpl(exec, (char*)(this + 1), params)
        {
        }
    };

    ContImpl* makeContImpl(CoroExecutorImpl* exec, SpawnParams params) {
        if (params.stackPtr) {
            return new ExtStackContImpl(exec, params);
        } else {
            return new (params.stackSize) HeapContImpl(exec, params);
        }
    }

    struct JoinPipe {
        ScopedFD r;
        ScopedFD w;

        JoinPipe() {
            createSocketPairFD(r, w);
            w.setNonBlocking();
        }
    };

    // A task pool that never runs anything: submit only queues, and whoever
    // ticks -- the main thread, inside MainExecutor::pollOnce -- runs the batch
    // on its own stack. That is what keeps user code on the thread that owns the
    // window, the GL context and the text backends.
    struct QueuePool: public ThreadPool {
        Mutex* mutex_;
        ScopedFD wakeR_;
        ScopedFD wakeW_;
        IntrusiveList queue_;
        u64 owner_;

        QueuePool(ObjPool* pool)
            : mutex_(Mutex::create(pool))
            , owner_(Thread::currentThreadId())
        {
            createSocketPairFD(wakeR_, wakeW_);
            wakeR_.setNonBlocking();
            wakeW_.setNonBlocking();
        }

        void submitTasks(IntrusiveList& tasks) noexcept override {
            LockGuard lock(mutex_);

            queue_.pushBack(tasks);

            char b = 1;

            stdWrite(wakeW_.get(), &b, 1);
        }

        bool workerId(size_t* id) noexcept override {
            if (Thread::currentThreadId() != owner_) {
                return false;
            }

            *id = 0;

            return true;
        }

        void flushLocal() noexcept override {
        }

        void join() noexcept override {
        }

        bool empty() noexcept {
            LockGuard lock(mutex_);

            return queue_.empty();
        }

        // True when at least one continuation is queued after waiting no longer
        // than the deadline (~0 means forever).
        bool wait(u64 deadlineUs) noexcept {
            if (!empty()) {
                return true;
            }

            i32 timeoutMs = -1;

            if (deadlineUs != ~0ull) {
                const u64 now = monotonicNowUs();
                const u64 left = deadlineUs > now ? deadlineUs - now : 0;

                timeoutMs = (i32)min((left + 999) / 1000, (u64)60000);
            }

            StdPollFD pfd{wakeR_.get(), stdPollIn, 0};

            stdPoll(&pfd, 1, timeoutMs);

            char buf[64];

            while (stdRead(wakeR_.get(), buf, sizeof(buf)) > 0) {
            }

            return !empty();
        }

        // Runs the batch queued right now, on the calling thread. A fiber that
        // yields inside the batch re-queues itself; that is the next tick, not
        // this one, so a yielding loop cannot starve the caller.
        bool drain() noexcept {
            IntrusiveList local;

            {
                LockGuard lock(mutex_);

                queue_.xchg(local);
            }

            bool ran = false;

            while (auto task = (Task*)local.popFrontOrNull()) {
                ran = true;
                task->run();
            }

            return ran;
        }
    };

    struct CoroExecutorImpl: public CoroExecutor {
        alignas(64) int inflight_ = 0;
        JoinPipe* join_;
        Vector<ContImpl*> conts_;
        IoReactor* io_;
        ThreadPool* pool_;

        CoroExecutorImpl(ObjPool* pool, size_t threads);
        // Injected dispatch pool, `slots` continuation slots: the shape a
        // caller-driven executor (MainExecutor) needs.
        CoroExecutorImpl(ObjPool* pool, ThreadPool* tasks, size_t slots);
        ~CoroExecutorImpl() noexcept;

        void join() noexcept override;
        void spawnRun(SpawnParams params) override;

        ContImpl** contSlot() {
            size_t id;

            if (pool_->workerId(&id)) {
                return &conts_.mutData()[id];
            }

            return nullptr;
        }

        ContImpl* currentCont() {
            ContImpl** slot = contSlot();

            return slot != nullptr ? *slot : nullptr;
        }

        void* currentCoroId() const noexcept override {
            size_t id;

            if (((CoroExecutorImpl*)this)->pool_->workerId(&id)) {
                return ((CoroExecutorImpl*)this)->conts_[id];
            }

            return nullptr;
        }

        void yield() noexcept override;

        Event* createEvent(void* buf) override;
        Thread* createThread(ObjPool* pool) override;
        CondVar* createCondVar(ObjPool* pool) override;
        Mutex* createSemaphoreImpl(ObjPool* pool, size_t initial) override;

        IoReactor* io() noexcept override {
            return io_;
        }

        ThreadPool* pool() noexcept override {
            return pool_;
        }

        void parkWith(Runable&&, Task**) noexcept override;
        void offloadRun(ThreadPool* pool, Runable&& work) override;
    };
}

CoroExecutorImpl::CoroExecutorImpl(ObjPool* pool, size_t threads)
    : join_(pool->make<JoinPipe>())
    , io_(IoReactor::create(pool, this, threads))
    , pool_(ThreadPool::workStealing(pool, threads, io_->hooks()))
{
    for (size_t i = 0; i < threads; ++i) {
        conts_.pushBack(nullptr);
    }
}

CoroExecutorImpl::CoroExecutorImpl(ObjPool* pool, ThreadPool* tasks, size_t slots)
    : join_(pool->make<JoinPipe>())
    , io_(IoReactor::create(pool, this, slots ? slots : 1))
    , pool_(tasks)
{
    for (size_t i = 0; i < slots; ++i) {
        conts_.pushBack(nullptr);
    }
}

void CoroExecutorImpl::spawnRun(SpawnParams params) {
    makeContImpl(this, params)->reSchedule();
}

void CoroExecutorImpl::yield() noexcept {
    auto c = currentCont();

    c->park([c] {
        c->reSchedule();
    });
}

CoroExecutorImpl::~CoroExecutorImpl() noexcept {
    join();
}

void CoroExecutorImpl::join() noexcept {
    while (stdAtomicFetch(&inflight_, MemoryOrder::Acquire) > 0) {
        char b;

        join_->r.read(&b, 1);
    }
}

ContImpl::ContImpl(CoroExecutorImpl* exec, void* ctxBuf, SpawnParams params) noexcept
    : exec_(exec)
    , ctx_{Context::create(ctxBuf, params.stackPtr, params.stackSize, *this)}
    , workerCtx_(nullptr)
    , runable_(params.runable)
{
    stdAtomicAddAndFetch(&exec_->inflight_, 1, MemoryOrder::Relaxed);
}

ContImpl::~ContImpl() {
    if (stdAtomicAddAndFetch(&exec_->inflight_, -1, MemoryOrder::Release) == 0) {
        char b = 1;

        exec_->join_->w.write(&b, 1);
    }
}

void ContImpl::reSchedule() noexcept {
    STD_ASSERT(!workerCtx_);
    exec_->pool_->submitTask(this);
}

void ContImpl::parkWith(Runable* afterSuspend) noexcept {
    runable_ = afterSuspend;
    STD_ASSERT(exec_->currentCont() == this);
    ctx_->switchTo(*workerCtx_);
}

void ContImpl::run() noexcept {
    if (workerCtx_) {
        exchange(runable_, nullptr)->run();
        ctx_->switchTo(*workerCtx_);

        return;
    }

    auto slot = exec_->contSlot();

    *slot = this;
    (workerCtx_ = Context::create(alloca(Context::implSize())))->switchTo(*ctx_.ptr);
    delete workerCtx_;
    workerCtx_ = nullptr;
    *slot = nullptr;

    if (auto as = runable_; as) {
        runable_ = nullptr;
        return as->run();
    }

    // Continuations are allocated with allocateMemory (malloc), so they cannot
    // be released with operator delete: run the destructor and free the block
    // the same way it was made.
    this->~ContImpl();
    deallocateMemory(this);
}

SpawnParams::SpawnParams() noexcept
    : stackSize(16 * 1024)
    , stackPtr(nullptr)
    , runable(nullptr)
{
}

void CoroExecutorImpl::parkWith(Runable&& afterSuspend, Task** out) noexcept {
    auto cont = currentCont();
    *out = cont;
    cont->parkWith(&afterSuspend);
}

void CoroExecutorImpl::offloadRun(ThreadPool* pool, Runable&& work) {
    auto cont = currentCont();

    cont->park([pool, cont, &work] {
        pool->submit([cont, &work] {
            work.run();
            cont->reSchedule();
        });
    });
}

Event* CoroExecutorImpl::createEvent(void* buf) {
    struct CoroEventImpl: public Event, public Newable {
        CoroExecutorImpl* exec_;
        ContImpl* waiter_;

        CoroEventImpl(CoroExecutorImpl* exec) noexcept
            : exec_(exec)
            , waiter_(nullptr)
        {
        }

        void wait(Runable& cb) noexcept override {
            (waiter_ = exec_->currentCont())->parkWith(&cb);
        }

        void signal() noexcept override {
            waiter_->reSchedule();
        }

        static void operator delete(void*) noexcept {
        }
    };

    return new (buf) CoroEventImpl(this);
}

CondVar* CoroExecutorImpl::createCondVar(ObjPool* pool) {
    struct CoroCondVarImpl: public CondVar {
        Mutex* queueMutex_;
        IntrusiveList waiters_;

        CoroCondVarImpl(ObjPool* pool, CoroExecutorImpl* exec) noexcept
            : queueMutex_(Mutex::createSpinLock(pool, exec))
        {
        }

        CoroExecutorImpl* exec() noexcept {
            return (CoroExecutorImpl*)queueMutex_->nativeHandle();
        }

        void wait(Mutex* mutex) noexcept override {
            queueMutex_->lock();
            auto cont = exec()->currentCont();
            waiters_.pushBack(cont);
            cont->park([&] {
                queueMutex_->unlock();
                mutex->unlock();
            });
            mutex->lock();
        }

        void signal() noexcept override {
            auto node = LockGuard(queueMutex_).run([&] {
                return (ContImpl*)(Task*)waiters_.popFrontOrNull();
            });

            if (node) {
                node->reSchedule();
            }
        }

        void broadcast() noexcept override {
            IntrusiveList tmp;

            LockGuard(queueMutex_).run([&] {
                tmp.xchg(waiters_);
            });

            while (auto node = (ContImpl*)(Task*)tmp.popFrontOrNull()) {
                node->reSchedule();
            }
        }
    };

    return pool->make<CoroCondVarImpl>(pool, this);
}

Thread* CoroExecutorImpl::createThread(ObjPool* pool) {
    struct CoroThreadImpl: public Thread {
        Semaphore* sem_;

        CoroThreadImpl(Semaphore* sem) noexcept
            : sem_(sem)
        {
        }

        void start(Runable& runable) override {
            ((CoroExecutor*)sem_->nativeHandle())->spawn([this, &runable] {
                runable.run();
                sem_->post();
            });
        }

        void join() noexcept override {
            sem_->wait();
        }

        u64 threadId() const noexcept override {
            return (u64)(size_t)this;
        }
    };

    return pool->make<CoroThreadImpl>(Semaphore::create(pool, 0, this));
}

Mutex* CoroExecutorImpl::createSemaphoreImpl(ObjPool* pool, size_t initial) {
    struct CoroSemaphoreImpl: public Mutex {
        Mutex* lock_;
        IntrusiveList waiters_;
        Semaphore* threadSem_;
        size_t count_;
        size_t threadWaiters_;

        CoroSemaphoreImpl(Mutex* lock, Semaphore* threadSem, size_t initial) noexcept
            : lock_(lock)
            , threadSem_(threadSem)
            , count_(initial)
            , threadWaiters_(0)
        {
        }

        void post() noexcept override {
            lock_->lock();

            if (auto cont = (ContImpl*)(Task*)waiters_.popFrontOrNull(); cont) {
                lock_->unlock();
                cont->reSchedule();
                return;
            }

            if (threadWaiters_ > 0) {
                --threadWaiters_;
                lock_->unlock();
                threadSem_->post();
                return;
            }

            ++count_;
            lock_->unlock();
        }

        void wait() noexcept override {
            lock_->lock();

            if (count_ > 0) {
                --count_;
                lock_->unlock();
                return;
            }

            // A waiter on this executor's thread is a fiber: park it and let the
            // worker run the producers. Anyone else (the main thread, a caller
            // that only supplies the executor) waits on an ordinary semaphore.
            auto* exec = (CoroExecutorImpl*)(CoroExecutor*)nativeHandle();

            if (auto cont = exec->currentCont(); cont != nullptr) {
                waiters_.pushBack(cont);
                cont->park([&] {
                    lock_->unlock();
                });
                return;
            }

            ++threadWaiters_;
            lock_->unlock();
            threadSem_->wait();
        }

        void* nativeHandle() noexcept override {
            return lock_->nativeHandle();
        }

        bool tryWait() noexcept override {
            lock_->lock();

            if (count_ > 0) {
                --count_;
                lock_->unlock();

                return true;
            }

            lock_->unlock();

            return false;
        }
    };

    return pool->make<CoroSemaphoreImpl>(Mutex::createSpinLock(pool, this), Semaphore::create(pool, 0), initial);
}

Semaphore* CoroExecutor::createSemaphore(ObjPool* pool, size_t initial) {
    return createSemaphoreImpl(pool, initial);
}

Mutex* CoroExecutor::createMutex(ObjPool* pool) {
    return createSemaphoreImpl(pool, 1);
}

struct MainExecutorImpl final: public CoroExecutorImpl, public MainExecutor {
    QueuePool* queue_;

    MainExecutorImpl(ObjPool* pool)
        : CoroExecutorImpl(pool, queue_ = pool->make<QueuePool>(pool), 1)
    {
    }

    void join() noexcept override {
        while (stdAtomicFetch(&inflight_, MemoryOrder::Acquire) > 0) {
            if (!pollOnce(monotonicNowUs() + 2000)) {
                stdYield();
            }
        }
    }

    bool pollOnce(u64 deadlineUs) override {
        if (!queue_->wait(deadlineUs)) {
            return false;
        }

        return queue_->drain();
    }

    CoroExecutor* coro() noexcept override {
        return this;
    }
};

CoroExecutor* CoroExecutor::create(ObjPool* pool, size_t threads) {
    return pool->make<CoroExecutorImpl>(pool, threads);
}

MainExecutor* MainExecutor::create(ObjPool* pool) {
    return pool->make<MainExecutorImpl>(pool);
}

SpawnParams& SpawnParams::setStackSize(size_t v) noexcept {
    stackSize = v;

    return *this;
}

SpawnParams& SpawnParams::setStackPtr(void* v) noexcept {
    stackPtr = v;

    return *this;
}

SpawnParams& SpawnParams::setRunablePtr(Runable* v) noexcept {
    runable = v;

    return *this;
}

SpawnParams& SpawnParams::setStack(void* v, size_t len) noexcept {
    return setStackPtr(v).setStackSize(len);
}

SpawnParams& SpawnParams::setStack(ObjPool* v, size_t len) noexcept {
    return setStack(v->allocate(len), len);
}
