#ifndef NMOS_CONNECTION_ACTIVATION_H
#define NMOS_CONNECTION_ACTIVATION_H

#include <functional>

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
    struct resource;

    // Whether some of the IS-05 callbacks are called with the model lock held (the default) or without it
    //
    // with_model_lock: every callback is called with the model locked, and may read but should not write directly to the model.
    // While a callback runs, the node answers no other request. This is the behaviour of earlier versions.
    //
    // without_model_lock: for an implementation whose callbacks may wait, e.g. for another process.
    // These callbacks are called without the model lock:
    // - the connection_resource_patch_validator, during PATCH /staged, POST /bulk and the Node API /receivers/{receiverId}/target
    // - the connection_resource_auto_resolver and connection_sender_transportfile_setter, during an activation
    // They are given copies of the resources, which stay valid while they run. The sender or receiver is marked busy for
    // that time: requests that would change it wait, bounded by immediate_activation_max; requests for other resources
    // are served. Activations of different resources may run at the same time, on different threads. A callback that
    // reads the model must take the model lock itself (e.g. model.read_lock()), and must not hold it while it waits.
    // The transport_file_parser, connection_activation_handler and control_protocol_connection_activation_handler
    // are still called with the model locked, as above.
    // Since a request may then still be in progress when the server is closed, nmos::experimental::make_node_server sets
    // nmos::server::requests_in_progress, so that the server's close() waits for the requests in progress, which call no further
    // callbacks once shutdown has begun, until their responses have been sent, and the connection_activation_thread waits for
    // the running activations. So the model, the log gate and the callbacks may be destroyed as soon as the server has been
    // closed, as with the model lock. The wait lasts as long as the callbacks that are running at the time, and as long as
    // the fetch of the sender's transport file by a Node API /target request, i.e. up to the HTTP client's timeout.
    enum class connection_callback_locking
    {
        with_model_lock,
        without_model_lock
    };

    // a connection_resource_auto_resolver overwrites every instance of "auto" in the specified transport_params array for the specified (IS-04/IS-05) sender/connection_sender or receiver/connection_receiver
    // it may throw e.g. web::json::json_exception or std::runtime_error, which will prevent activation and for immediate activations cause a 500 Internal Error status code to be returned
    // with nmos::connection_callback_locking::without_model_lock, it is called without the model lock, with copies of the resources, and may wait
    typedef std::function<void(const nmos::resource& resource, const nmos::resource& connection_resource, web::json::value& transport_params)> connection_resource_auto_resolver;

    // a connection_sender_transportfile_setter updates the specified /transportfile endpoint for the specified (IS-04/IS-05) sender/connection_sender
    // this callback should not throw exceptions, as the active transport parameters will already have been changed and those changes will not be rolled back
    // with nmos::connection_callback_locking::without_model_lock, it is called without the model lock, with copies of the resources, and may wait;
    // it is called before the active transport parameters are changed in the model, so an exception prevents activation, like one from the auto resolver
    typedef std::function<void(const nmos::resource& sender, const nmos::resource& connection_sender, web::json::value& endpoint_transportfile)> connection_sender_transportfile_setter;

    // a connection_activation_handler is a notification that the active parameters for the specified (IS-04/IS-05) sender/connection_sender or receiver/connection_receiver have changed
    // this callback should not throw exceptions, as the active transport parameters will already have been changed and those changes will not be rolled back
    // it is always called with the model lock held, after the active transport parameters have been changed in the model
    typedef std::function<void(const nmos::resource& resource, const nmos::resource& connection_resource)> connection_activation_handler;

    // a control_protocol_connection_activation_handler is a notification that the active parameters for the specified (IS-05) sender/connection_sender or receiver/connection_receiver have changed
    // this callback should not throw exceptions
    typedef std::function<void(const nmos::resource& resource, const nmos::resource& connection_resource)> control_protocol_connection_activation_handler;

    // callbacks from this function are called with the model locked, and may read but should not write directly to the model
    void connection_activation_thread(nmos::node_model& model, connection_resource_auto_resolver resolve_auto, connection_sender_transportfile_setter set_transportfile, connection_activation_handler connection_activated, control_protocol_connection_activation_handler control_protocol_connection_activation, slog::base_gate& gate);

    // callbacks from this function are called with or without the model lock, as specified, see nmos::connection_callback_locking
    void connection_activation_thread(nmos::node_model& model, connection_resource_auto_resolver resolve_auto, connection_sender_transportfile_setter set_transportfile, connection_activation_handler connection_activated, control_protocol_connection_activation_handler control_protocol_connection_activation, connection_callback_locking locking, slog::base_gate& gate);
}

#endif
