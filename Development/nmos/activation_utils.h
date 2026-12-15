#ifndef NMOS_ACTIVATION_UTILS_H
#define NMOS_ACTIVATION_UTILS_H

#include "nmos/id.h"
#include "nmos/mutex.h" // forward declarations of nmos::read_lock, nmos::write_lock
#include "nmos/type.h"

namespace web
{
    namespace json
    {
        class value;
    }
}

namespace slog
{
    class base_gate;
}

namespace nmos
{
    struct node_model;
    struct tai;

    // Construct a 'not pending' activation response object with all null values
    web::json::value make_activation();

    // Helper functions extracted from the Connection API implementation that can also be applied to the Channel Mapping API
    namespace details
    {
        enum activation_state { immediate_activation_pending, scheduled_activation_pending, activation_not_pending, staging_only };

        // Discover which kind of activation this is, or whether it is only a request for staging
        activation_state get_activation_state(const web::json::value& activation);

        // Calculate the absolute TAI from the requested time of a scheduled activation
        nmos::tai get_absolute_requested_time(const web::json::value& activation, const nmos::tai& request_time);

        // Set the appropriate fields of the response/staged activation from the specified request
        void merge_activation(web::json::value& activation, const web::json::value& request_activation, const nmos::tai& request_time);

        bool wait_immediate_activation_not_pending(nmos::node_model& model, nmos::read_lock& lock, const std::pair<nmos::id, nmos::type>& id_type);
        bool wait_immediate_activation_not_pending(nmos::node_model& model, nmos::write_lock& lock, const std::pair<nmos::id, nmos::type>& id_type);

        void handle_immediate_activation_pending(nmos::node_model& model, nmos::write_lock& lock, const std::pair<nmos::id, nmos::type>& id_type, web::json::value& response_activation, slog::base_gate& gate);

        // Busy IS-05 senders and receivers
        //
        // When the node implementation opts in to having the IS-05 callbacks called without the model lock,
        // a sender or receiver is marked busy, in nmos::node_model::busy_connection_resources, while a callback
        // runs for it without the lock. A request that would change a busy resource waits until it is no longer busy;
        // requests for other resources are served in the meantime.
        // When the node implementation does not opt in, no resource is ever marked busy.

        // Check whether the specified IS-05 resource is busy (the model lock must be held)
        bool is_connection_resource_busy(const nmos::node_model& model, const std::pair<nmos::id, nmos::type>& id_type);

        // wait for the specified IS-05 resource not to be busy
        // or for the server to be shut down
        // or for the timeout (immediate_activation_max) to expire, in which case the result is false
        bool wait_connection_resource_not_busy(nmos::node_model& model, nmos::write_lock& lock, const std::pair<nmos::id, nmos::type>& id_type);

        // wait for the staged activation mode of the specified IS-05 resource to be set to something other than "activate_immediate"
        // and for the resource not to be busy
        // or for the resource to have vanished (unexpected!)
        // or for the server to be shut down
        // or for the timeout (immediate_activation_max) to expire, in which case the result is false
        bool wait_immediate_activation_not_pending_and_not_busy(nmos::node_model& model, nmos::write_lock& lock, const std::pair<nmos::id, nmos::type>& id_type);

        // Marks an IS-05 resource busy for as long as it exists
        // The model lock must be held to construct the guard. It may be released while the guard exists, so that a callback
        // can run without it. The guard removes the mark on every exit, including exceptions and shutdown: if the lock is not
        // held at that time, the guard takes it to remove the mark, then releases it again. Every removal increments
        // nmos::node_model::busy_connection_resources_released and notifies the model condition.
        class connection_resource_busy_guard
        {
        public:
            // the resource must not be busy already, otherwise std::logic_error is thrown
            connection_resource_busy_guard(nmos::node_model& model, nmos::write_lock& lock, const std::pair<nmos::id, nmos::type>& id_type);
            // take over the mark of a resource that is already busy, e.g. marked by another thread (the lock need not be held)
            connection_resource_busy_guard(nmos::node_model& model, nmos::write_lock& lock, const std::pair<nmos::id, nmos::type>& id_type, nmos::adopt_lock_t);
            ~connection_resource_busy_guard();

            connection_resource_busy_guard(const connection_resource_busy_guard&) = delete;
            connection_resource_busy_guard& operator=(const connection_resource_busy_guard&) = delete;

            // remove the mark now, rather than on destruction (the model lock must be held)
            void release();

        private:
            nmos::node_model& model;
            nmos::write_lock& lock;
            std::pair<nmos::id, nmos::type> id_type;
            bool released;
        };
    }
}

#endif
