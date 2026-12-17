// The first "test" is of course whether the header compiles standalone
#include "nmos/activation_utils.h"

#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>
#include "bst/test/test.h"
#include "nmos/connection_resources.h"
#include "nmos/model.h"

namespace
{
    // a node model with one IS-05 receiver, and a short timeout for the waits
    void init_model(nmos::node_model& model, const nmos::id& receiver_id)
    {
        model.settings[nmos::fields::immediate_activation_max] = web::json::value::number(1);
        nmos::insert_resource(model.connection_resources, nmos::make_connection_rtp_receiver(receiver_id, false));
    }

    template <typename Duration>
    double seconds(Duration duration)
    {
        return std::chrono::duration_cast<std::chrono::duration<double>>(duration).count();
    }
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionResourceBusyGuard)
{
    nmos::node_model model;
    const std::pair<nmos::id, nmos::type> receiver{ nmos::make_id(), nmos::types::receiver };
    const std::pair<nmos::id, nmos::type> sender{ nmos::make_id(), nmos::types::sender };

    auto lock = model.write_lock();

    BST_REQUIRE(!nmos::details::is_connection_resource_busy(model, receiver));
    {
        nmos::details::connection_resource_busy_guard guard(model, lock, receiver);
        BST_REQUIRE(nmos::details::is_connection_resource_busy(model, receiver));
        BST_REQUIRE(!nmos::details::is_connection_resource_busy(model, sender));

        // one mark per resource at a time
        BST_REQUIRE_THROW(nmos::details::connection_resource_busy_guard(model, lock, receiver), std::logic_error);
        BST_REQUIRE(nmos::details::is_connection_resource_busy(model, receiver));

        // other resources may be marked at the same time
        nmos::details::connection_resource_busy_guard other(model, lock, sender);
        BST_REQUIRE(nmos::details::is_connection_resource_busy(model, sender));
    }
    BST_REQUIRE(!nmos::details::is_connection_resource_busy(model, receiver));
    BST_REQUIRE(!nmos::details::is_connection_resource_busy(model, sender));
    BST_REQUIRE_EQUAL(2u, model.busy_connection_resources_released);
    BST_REQUIRE(model.busy_connection_resources.empty());
    BST_REQUIRE(lock.owns_lock());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionResourceBusyGuardRelease)
{
    nmos::node_model model;
    const std::pair<nmos::id, nmos::type> receiver{ nmos::make_id(), nmos::types::receiver };

    auto lock = model.write_lock();
    {
        nmos::details::connection_resource_busy_guard guard(model, lock, receiver);
        guard.release();
        BST_REQUIRE(!nmos::details::is_connection_resource_busy(model, receiver));
        BST_REQUIRE_EQUAL(1u, model.busy_connection_resources_released);

        // once released, the resource may be marked again
        nmos::details::connection_resource_busy_guard again(model, lock, receiver);
        BST_REQUIRE(nmos::details::is_connection_resource_busy(model, receiver));
    }
    // the released guard does not remove the mark a second time
    BST_REQUIRE_EQUAL(2u, model.busy_connection_resources_released);
    BST_REQUIRE(model.busy_connection_resources.empty());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionResourceBusyGuardExceptionWithoutLock)
{
    nmos::node_model model;
    const std::pair<nmos::id, nmos::type> receiver{ nmos::make_id(), nmos::types::receiver };

    auto lock = model.write_lock();
    try
    {
        nmos::details::connection_resource_busy_guard guard(model, lock, receiver);

        // a callback runs without the lock, and throws
        lock.unlock();
        throw std::runtime_error("callback failed");
    }
    catch (const std::runtime_error&)
    {
    }

    // the guard took the lock to remove the mark, and left the lock as it found it
    BST_REQUIRE(!lock.owns_lock());
    lock.lock();
    BST_REQUIRE(!nmos::details::is_connection_resource_busy(model, receiver));
    BST_REQUIRE_EQUAL(1u, model.busy_connection_resources_released);
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testWaitConnectionResourceNotBusy)
{
    nmos::node_model model;
    const std::pair<nmos::id, nmos::type> receiver{ nmos::make_id(), nmos::types::receiver };
    init_model(model, receiver.first);

    std::promise<void> marked;
    auto marked_future = marked.get_future();

    // another thread marks the resource busy, runs a 'callback' without the lock, then takes it back and removes the mark
    std::thread busy([&]
    {
        auto lock = model.write_lock();
        nmos::details::connection_resource_busy_guard guard(model, lock, receiver);
        marked.set_value();
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        lock.lock();
    });

    marked_future.wait();

    auto lock = model.write_lock();
    const auto start = std::chrono::steady_clock::now();
    BST_REQUIRE(nmos::details::wait_connection_resource_not_busy(model, lock, receiver));
    const auto waited = seconds(std::chrono::steady_clock::now() - start);
    lock.unlock();
    busy.join();

    BST_REQUIRE(!nmos::details::is_connection_resource_busy(model, receiver));
    // waited for the 'callback', but not for the timeout
    BST_REQUIRE_GT(waited, 0.1);
    BST_REQUIRE_LT(waited, 0.9);
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testWaitConnectionResourceNotBusyTimeout)
{
    nmos::node_model model;
    const std::pair<nmos::id, nmos::type> receiver{ nmos::make_id(), nmos::types::receiver };
    init_model(model, receiver.first);

    auto lock = model.write_lock();
    nmos::details::connection_resource_busy_guard guard(model, lock, receiver);

    // nobody removes the mark, so the waits time out after immediate_activation_max
    const auto start = std::chrono::steady_clock::now();
    BST_REQUIRE(!nmos::details::wait_connection_resource_not_busy(model, lock, receiver));
    BST_REQUIRE(!nmos::details::wait_immediate_activation_not_pending_and_not_busy(model, lock, receiver));
    const auto waited = seconds(std::chrono::steady_clock::now() - start);
    BST_REQUIRE_GT(waited, 1.9);
    BST_REQUIRE(lock.owns_lock());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testWaitImmediateActivationNotPendingIgnoresBusy)
{
    nmos::node_model model;
    const std::pair<nmos::id, nmos::type> receiver{ nmos::make_id(), nmos::types::receiver };
    init_model(model, receiver.first);

    auto lock = model.write_lock();
    nmos::details::connection_resource_busy_guard guard(model, lock, receiver);

    // the existing wait, used e.g. by GET /staged, only waits for an in-flight immediate activation, not for a busy resource
    const auto start = std::chrono::steady_clock::now();
    BST_REQUIRE(nmos::details::wait_immediate_activation_not_pending(model, lock, receiver));
    BST_REQUIRE_LT(seconds(std::chrono::steady_clock::now() - start), 0.5);
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testWaitConnectionResourceNotBusyShutdown)
{
    nmos::node_model model;
    const std::pair<nmos::id, nmos::type> receiver{ nmos::make_id(), nmos::types::receiver };
    init_model(model, receiver.first);

    std::promise<void> waiting;
    auto waiting_future = waiting.get_future();

    std::thread shutdown([&]
    {
        waiting_future.wait();
        model.controlled_shutdown();
    });

    auto lock = model.write_lock();
    nmos::details::connection_resource_busy_guard guard(model, lock, receiver);

    // shutdown ends the wait, before the timeout, although the resource is still busy
    waiting.set_value();
    const auto start = std::chrono::steady_clock::now();
    BST_REQUIRE(nmos::details::wait_immediate_activation_not_pending_and_not_busy(model, lock, receiver));
    BST_REQUIRE_LT(seconds(std::chrono::steady_clock::now() - start), 0.9);
    BST_REQUIRE(model.shutdown);
    BST_REQUIRE(nmos::details::is_connection_resource_busy(model, receiver));

    lock.unlock();
    shutdown.join();
}
