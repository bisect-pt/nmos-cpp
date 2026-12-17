#ifndef NMOS_MODEL_H
#define NMOS_MODEL_H

#include <cstdint>
#include <map>
#include <set>
#include <utility>
#include "nmos/mutex.h"
#include "nmos/resources.h"
#include "nmos/settings.h"
#include "nmos/thread_utils.h"

// NMOS Node and Registry models
namespace nmos
{
    struct base_model
    {
        // mutex to be used to protect the members of the model from simultaneous access by multiple threads
        mutable nmos::mutex mutex;

        // condition to be used to wait for, and notify other threads about, changes to any member of the model
        // including the shutdown flag
        mutable nmos::condition_variable condition;

        // condition to be used to wait until, and notify other threads when, shutdown is initiated
        // by setting the shutdown flag
        mutable nmos::condition_variable shutdown_condition;

        // application-wide configuration
        nmos::settings settings = web::json::value::object();

        // flag indicating whether shutdown has been initiated
        bool shutdown = false;

        // convenience functions
        // (the mutex and conditions may be used directly as well)

        nmos::read_lock read_lock() const { return nmos::read_lock{ mutex }; }
        nmos::write_lock write_lock() const { return nmos::write_lock{ mutex }; }
        void notify() const { return condition.notify_all(); }

        template <class ReadOrWriteLock>
        void wait(ReadOrWriteLock& lock)
        {
            condition.wait(lock);
        }

        template <class ReadOrWriteLock, class Predicate>
        void wait(ReadOrWriteLock& lock, Predicate pred)
        {
            condition.wait(lock, pred);
        }

        template <class ReadOrWriteLock, class TimePoint>
        cv_status wait_until(ReadOrWriteLock& lock, const TimePoint& abs_time)
        {
            return details::wait_until(condition, lock, abs_time);
        }

        template <class ReadOrWriteLock, class TimePoint, class Predicate>
        bool wait_until(ReadOrWriteLock& lock, const TimePoint& abs_time, Predicate pred)
        {
            return details::wait_until(condition, lock, abs_time, pred);
        }

        template <class ReadOrWriteLock, class Duration>
        cv_status wait_for(ReadOrWriteLock& lock, const Duration& rel_time)
        {
            return details::wait_for(condition, lock, rel_time);
        }

        template <class ReadOrWriteLock, class Duration, class Predicate>
        bool wait_for(ReadOrWriteLock& lock, const Duration& rel_time, Predicate pred)
        {
            return details::wait_for(condition, lock, rel_time, pred);
        }

        void controlled_shutdown()
        {
            {
                auto lock = write_lock();
                shutdown = true;
            }
            notify();
            shutdown_condition.notify_all();
        }
    };

    struct model : base_model
    {
        // IS-04 resources for this node
        nmos::resources node_resources;
    };

    struct node_model : model
    {
        // IS-05 senders and receivers for this node
        // see nmos/connection_resources.h
        nmos::resources connection_resources;

        // IS-05 senders and receivers that are busy with a callback running without the model lock
        // (only when the node implementation has opted in to that; otherwise this set is always empty)
        // requests for a busy resource wait until it is no longer busy; requests for other resources are served
        // see nmos::details::connection_resource_busy_guard in nmos/activation_utils.h
        std::set<std::pair<nmos::id, nmos::type>> busy_connection_resources;

        // incremented each time a resource is removed from busy_connection_resources, so that a thread
        // waiting on the model condition can tell that a resource it skipped may now be processed
        std::uint64_t busy_connection_resources_released = 0;

        // the requested_time of the in-flight immediate activation of each IS-05 sender and receiver whose PATCH request
        // stopped waiting for it after immediate_activation_max, while the activation was still running without the model lock,
        // so that the activation itself returns the staged activation to null when it ends
        // (only recorded when the IS-05 callbacks are called without the model lock)
        // see nmos::details::handle_immediate_activation_pending
        std::map<std::pair<nmos::id, nmos::type>, web::json::value> abandoned_immediate_activations;

        // IS-07 sources for this node
        // see nmos/events_resources.h
        nmos::resources events_resources;

        // IS-08 inputs and outputs for this node
        // see nmos/channelmapping_resources.h
        nmos::resources channelmapping_resources;

        // IS-11 senders, receivers, inputs and outputs for this node
        // see nmos/streamcompatibility_resources.h
        nmos::resources streamcompatibility_resources;

        // IS-12 resources for this node
        // see nmos/control_protocol_resources.h
        nmos::resources control_protocol_resources;
    };

    struct registry_model : model
    {
        // Resources added by IS-04 Registration API
        nmos::resources registry_resources;

        // Global configuration resource for IS-09 System API
        nmos::resource system_global_resource;
    };
}

#endif
