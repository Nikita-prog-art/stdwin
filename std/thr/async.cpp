#include "async.h"
#include "coro.h"
#include "pool.h"
#include "thread.h"
#include "semaphore.h"

#include <std/ptr/arc.h>
#include <std/mem/obj_pool.h>
#include <std/alg/exchange.h>

using namespace stl;

namespace {
    struct FutureImpl: public FutureIface {
        ARC arc;
        ObjPool::Ref semPool;
        Semaphore* sem;
        void* value;
        ProducerIface* prod;

        FutureImpl(ProducerIface* p) noexcept
            : semPool(ObjPool::fromMemory())
            , sem(Semaphore::create(semPool.mutPtr(), 0))
            , value(nullptr)
            , prod(p)
        {
        }

        FutureImpl(CoroExecutor* exec, ProducerIface* p) noexcept
            : semPool(ObjPool::fromMemory())
            , sem(Semaphore::create(semPool.mutPtr(), 0, exec))
            , value(nullptr)
            , prod(p)
        {
        }

        ~FutureImpl() noexcept override {
            prod->del(value);
            delete prod;
        }

        i32 ref() noexcept override {
            return arc.ref();
        }

        i32 unref() noexcept override {
            return arc.unref();
        }

        i32 refCount() const noexcept override {
            return arc.refCount();
        }

        void* wait() noexcept override {
            sem->wait();
            return value;
        }

        void* posted() noexcept override {
            return value;
        }

        void* release() noexcept override {
            return exchange(value, nullptr);
        }

        void execute() {
            value = prod->run();
            sem->post();
        }
    };
}

FutureIfaceRef stl::asyncImpl(ProducerIface* prod) {
    auto fi = makeIntrusivePtr(new FutureImpl(prod));
    auto pool = ObjPool::fromMemory();

    auto r = makeRunablePtr([fi, pool] mutable {
        fi->execute();
    });

    Thread::create(pool.mutPtr(), *r);

    return fi.mutPtr();
}

FutureIfaceRef stl::asyncImpl(ProducerIface* prod, ThreadPool* pool) {
    auto fi = makeIntrusivePtr(new FutureImpl(prod));

    pool->submit([fi] mutable {
        fi->execute();
    });

    return fi.mutPtr();
}

FutureIfaceRef stl::asyncImpl(ProducerIface* prod, CoroExecutor* exec) {
    // A future made with an executor can be awaited from a fiber or from a plain
    // thread, so its semaphore has to understand both. The old choice looked at
    // where the future was created, but the wait can happen somewhere else:
    // spawned on the main thread and awaited inside a fiber, the plain semaphore
    // blocked the worker that had to run the producer.
    auto fi = makeIntrusivePtr(new FutureImpl(exec, prod));

    exec->spawn([fi] mutable {
        fi->execute();
    });

    return fi.mutPtr();
}
