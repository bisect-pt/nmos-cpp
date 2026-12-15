#include "nmos/connection_activation.h"

#include "detail/for_each_reversed.h"
#include "nmos/activation_mode.h"
#include "nmos/connection_api.h" // for nmos::set_connection_resource_active, etc.
#include "nmos/model.h"
#include "nmos/slog.h"
#include "nmos/thread_utils.h"

namespace nmos
{
    namespace
    {
        // log the exception being handled, which was thrown during the activation of the specified resource
        void log_connection_activation_exception(const std::pair<nmos::id, nmos::type>& id_type, slog::base_gate& gate)
        {
            // try-catch based on the exception handler in nmos::add_api_finally_handler
            try
            {
                throw;
            }
            catch (const web::json::json_exception& e)
            {
                slog::log<slog::severities::error>(gate, SLOG_FLF) << "JSON error for " << id_type << " during activation: " << e.what();
            }
            catch (const std::runtime_error& e)
            {
                slog::log<slog::severities::error>(gate, SLOG_FLF) << "Implementation error for " << id_type << " during activation: " << e.what();
            }
            catch (const std::logic_error& e)
            {
                slog::log<slog::severities::error>(gate, SLOG_FLF) << "Implementation error for " << id_type << " during activation: " << e.what();
            }
            catch (const std::exception& e)
            {
                slog::log<slog::severities::error>(gate, SLOG_FLF) << "Unexpected exception for " << id_type << " during activation: " << e.what();
            }
            catch (...)
            {
                slog::log<slog::severities::severe>(gate, SLOG_FLF) << "Unexpected unknown exception for " << id_type << " during activation";
            }
        }

        // Go through all connection resources, least recently updated first, to process the due activations, i.e. any immediate activations,
        // and any scheduled activations whose requested_time has passed, and to identify the next scheduled activation
        // activate(resource, id_type) is called for each due activation, and may modify that resource, but no other
        // returns the time of the next scheduled activation, or the maximum time point if there is none (the model lock must be held)
        template <typename Activate>
        nmos::tai_clock::time_point for_each_due_connection_activation(nmos::node_model& model, Activate activate, slog::base_gate& gate)
        {
            auto& by_updated = model.connection_resources.get<nmos::tags::updated>();

            const auto now = nmos::tai_clock::now();

            auto earliest_scheduled_activation = (nmos::tai_clock::time_point::max)();

            // since modify reorders the resource in this index, use for_each_reversed
            detail::for_each_reversed(by_updated.begin(), by_updated.end(), [&](const nmos::resource& resource)
            {
                if (!resource.has_data()) return;

                const std::pair<nmos::id, nmos::type> id_type{ resource.id, resource.type };

                auto& staged = nmos::fields::endpoint_staged(resource.data);
                auto& staged_activation = nmos::fields::activation(staged);
                auto& staged_mode_or_null = nmos::fields::mode(staged_activation);

                if (staged_mode_or_null.is_null()) return;

                const nmos::activation_mode staged_mode{ staged_mode_or_null.as_string() };

                if (nmos::activation_modes::activate_scheduled_absolute == staged_mode ||
                    nmos::activation_modes::activate_scheduled_relative == staged_mode)
                {
                    auto& staged_activation_time = nmos::fields::activation_time(staged_activation);
                    const auto scheduled_activation = nmos::time_point_from_tai(nmos::parse_version(staged_activation_time.as_string()));

                    if (scheduled_activation < now)
                    {
                        slog::log<slog::severities::info>(gate, SLOG_FLF) << "Processing scheduled activation for " << id_type;
                    }
                    else
                    {
                        if (scheduled_activation < earliest_scheduled_activation)
                        {
                            earliest_scheduled_activation = scheduled_activation;
                        }

                        return;
                    }
                }
                else if (nmos::activation_modes::activate_immediate == staged_mode)
                {
                    // check for cancelled in-flight immediate activation
                    if (nmos::fields::requested_time(staged_activation).is_null()) return;
                    // check for processed in-flight immediate activation
                    if (!nmos::fields::activation_time(staged_activation).is_null()) return;

                    slog::log<slog::severities::info>(gate, SLOG_FLF) << "Processing immediate activation for " << id_type;
                }
                else
                {
                    slog::log<slog::severities::severe>(gate, SLOG_FLF) << "Unexpected activation mode for " << id_type;
                    return;
                }

                activate(resource, id_type);
            });

            if ((nmos::tai_clock::time_point::max)() != earliest_scheduled_activation)
            {
                slog::log<slog::severities::more_info>(gate, SLOG_FLF) << "Next scheduled activation is at " << nmos::make_version(nmos::tai_from_time_point(earliest_scheduled_activation))
                    << " in about " << std::fixed << std::setprecision(3) << bst::chrono::duration_cast<bst::chrono::duration<double>>(earliest_scheduled_activation - now).count() << " seconds time";
            }

            return earliest_scheduled_activation;
        }
    }

    void connection_activation_thread(nmos::node_model& model, connection_resource_auto_resolver resolve_auto, connection_sender_transportfile_setter set_transportfile, connection_activation_handler connection_activated, control_protocol_connection_activation_handler monitor_connection_activated, slog::base_gate& gate)
    {
        connection_activation_thread(model, std::move(resolve_auto), std::move(set_transportfile), std::move(connection_activated), std::move(monitor_connection_activated), connection_callback_locking::with_model_lock, gate);
    }

    void connection_activation_thread(nmos::node_model& model, connection_resource_auto_resolver resolve_auto, connection_sender_transportfile_setter set_transportfile, connection_activation_handler connection_activated, control_protocol_connection_activation_handler monitor_connection_activated, connection_callback_locking /*locking*/, slog::base_gate& gate)
    {
        auto lock = model.write_lock(); // in order to update the resources

        auto most_recent_update = nmos::tai_min();
        auto earliest_scheduled_activation = (nmos::tai_clock::time_point::max)();

        for (;;)
        {
            // wait for the thread to be interrupted because there may be new scheduled activations, or immediate activations to process
            // or because the server is being shut down
            // or because it's time for the next scheduled activation
            model.wait_until(lock, earliest_scheduled_activation, [&] { return model.shutdown || most_recent_update < nmos::most_recent_update(model.connection_resources); });
            if (model.shutdown) break;

            // go through all connection resources
            // process any immediate activations
            // process any scheduled activations whose requested_time has passed
            // identify the next scheduled activation

            bool notify = false;

            earliest_scheduled_activation = for_each_due_connection_activation(model, [&](const nmos::resource& resource, const std::pair<nmos::id, nmos::type>& id_type)
            {
                const auto activation_time = nmos::tai_now();

                bool active = false;
                nmos::id connected_id;

                // Update the IS-05 and IS-04 resources

                // ensure nmos::set_connection_resource_not_pending is called to 'unlock' the resource for the Connection API implementation
                // after an exception; for immediate activations this will cause a 500 Internal Error status code to be returned
                const auto handle_connection_activation_exception = [&](const std::pair<nmos::id, nmos::type>& id_type)
                {
                    log_connection_activation_exception(id_type, gate);

                    nmos::modify_resource(model.connection_resources, id_type.first, [&](nmos::resource& connection_resource)
                    {
                        nmos::set_connection_resource_not_pending(connection_resource);
                    });
                };

                try
                {
                    auto matching_resource = find_resource(model.node_resources, id_type);
                    if (model.node_resources.end() == matching_resource)
                    {
                        throw std::logic_error("matching IS-04 resource not found");
                    }

                    nmos::modify_resource(model.connection_resources, id_type.first, [&](nmos::resource& connection_resource)
                    {
                        // Update the IS-05 resource's /active endpoint

                        nmos::set_connection_resource_active(connection_resource, [&](web::json::value& endpoint_active)
                        {
                            // the resolve_auto callback may throw exceptions, which will prevent activation in order that
                            // "if there is an error condition that means `auto` cannot be resolved, the active transport parameters
                            // must not change, and the underlying sender [or receiver] must continue as before."
                            // see https://specs.amwa.tv/is-05/releases/v1.1.0/APIs/ConnectionAPI.html#single_senders__senderid__active_get
                            resolve_auto(*matching_resource, connection_resource, nmos::fields::transport_params(endpoint_active));

                            active = nmos::fields::master_enable(endpoint_active);
                            // Senders indicate the connected receiver_id, receivers indicate the connected sender_id
                            auto& connected_id_or_null = nmos::types::sender == id_type.second ? nmos::fields::receiver_id(endpoint_active) : nmos::fields::sender_id(endpoint_active);
                            if (!connected_id_or_null.is_null()) connected_id = connected_id_or_null.as_string();
                        }, activation_time);

                        // Update an IS-05 sender's /transportfile endpoint

                        if (nmos::types::sender == id_type.second)
                        {
                            // hm, the matching IS-04 resource's subscription will not have been updated yet, but that probably doesn't matter to this callback?

                            // this callback should not throw exceptions, as the active transport parameters will already have been changed and those changes will not be rolled back
                            set_transportfile(*matching_resource, connection_resource, connection_resource.data[nmos::fields::endpoint_transportfile]);
                        }
                    });

                    // Update the IS-04 resource's subscription

                    nmos::modify_resource(model.node_resources, id_type.first, [&activation_time, &active, &connected_id](nmos::resource& resource)
                    {
                        nmos::set_resource_subscription(resource, active, connected_id, activation_time);
                    });

                    // Synchronous notification that the active parameters for the specified (IS-04/IS-05) sender/connection_sender or receiver/connection_receiver have changed
                    // and the underlying implementation should make or break this connection according to the values in the /active endpoint

                    if (connection_activated)
                    {
                        // this callback should not throw exceptions, as the active transport parameters will already have been changed and those changes will not be rolled back
                        connection_activated(*matching_resource, resource);
                    }

                    if (monitor_connection_activated)
                    {
                        // this callback should not throw exceptions
                        monitor_connection_activated(*matching_resource, resource);
                    }
                }
                catch (...)
                {
                    handle_connection_activation_exception(id_type);
                }

                notify = true;
            }, gate);

            if (notify)
            {
                slog::log<slog::severities::too_much_info>(gate, SLOG_FLF) << "Notifying node behaviour thread"; // and anyone else who cares...
                model.notify();
            }

            most_recent_update = nmos::most_recent_update(model.connection_resources);
        }
    }
}
