// The first "test" is of course whether the header compiles standalone
#include "nmos/connection_api.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
#include "boost/iostreams/device/null.hpp"
#include "boost/iostreams/stream.hpp"
#include "bst/test/test.h"
#include "nmos/api_utils.h" // for nmos::add_api_finally_handler, nmos::details::make_api_listener_handler
#include "nmos/connection_activation.h"
#include "nmos/connection_resources.h"
#include "nmos/json_fields.h"
#include "nmos/log_gate.h"
#include "nmos/model.h"
#include "nmos/node_api.h"
#include "nmos/node_api_target_handler.h"
#include "nmos/node_resources.h"
#include "nmos/server.h"
#include "nmos/transport.h"

namespace
{
    using web::json::value;
    using web::json::value_of;

    // long enough for a request that should complete at once, even on a busy machine
    const auto at_once = std::chrono::seconds(2);
    // long enough to be confident that a request that should wait is waiting
    const auto a_while = std::chrono::milliseconds(300);

    // check from another thread whether the model lock is held (by the calling thread)
    bool is_model_locked(const nmos::node_model& model)
    {
        return !std::async(std::launch::async, [&model]
        {
            if (!model.mutex.try_lock_shared()) return false;
            model.mutex.unlock_shared();
            return true;
        }).get();
    }

    // an auto resolver that blocks for the specified resources until the test releases it, or throws for the specified resources,
    // and records the resources it was called for, and whether the model lock was held
    struct blocking_resolver
    {
        struct call
        {
            nmos::id id;
            bool model_locked;
        };

        const nmos::node_model& model;
        std::set<nmos::id> blocked_ids; // may be changed before the first activation
        std::set<nmos::id> failed_ids; // likewise

        std::mutex mutex;
        std::condition_variable condition;
        bool released = false;
        std::vector<call> calls;

        explicit blocking_resolver(const nmos::node_model& model)
            : model(model)
        {}

        void operator()(const nmos::resource& resource, const nmos::resource&, value&)
        {
            const bool model_locked = is_model_locked(model);

            std::unique_lock<std::mutex> lock(mutex);
            calls.push_back({ resource.id, model_locked });
            condition.notify_all();

            if (blocked_ids.end() != blocked_ids.find(resource.id))
            {
                // safety net, so that a failing test does not hang
                condition.wait_for(lock, std::chrono::seconds(10), [this] { return released; });
            }
            if (failed_ids.end() != failed_ids.find(resource.id))
            {
                throw std::runtime_error("auto cannot be resolved");
            }
        }

        bool wait_for_calls(const nmos::id& id, size_t count)
        {
            std::unique_lock<std::mutex> lock(mutex);
            return condition.wait_for(lock, std::chrono::seconds(5), [&] { return count <= calls_for(id).size(); });
        }

        std::vector<call> calls_for(const nmos::id& id) const
        {
            std::vector<call> result;
            for (const auto& c : calls) if (id == c.id) result.push_back(c);
            return result;
        }

        std::vector<call> get_calls_for(const nmos::id& id)
        {
            std::lock_guard<std::mutex> lock(mutex);
            return calls_for(id);
        }

        void release()
        {
            std::lock_guard<std::mutex> lock(mutex);
            released = true;
            condition.notify_all();
        }
    };

    // a patch validator that blocks for one receiver until the test releases it
    // and records what it was called with, and whether the model lock was held
    struct blocking_validator
    {
        struct call
        {
            nmos::id id;
            value endpoint_staged;
            value connection_resource_staged;
            bool model_locked;
        };

        const nmos::node_model& model;
        nmos::id blocked_id; // may be changed before the first request

        std::mutex mutex;
        std::condition_variable condition;
        bool released = false;
        std::vector<call> calls;

        blocking_validator(const nmos::node_model& model, const nmos::id& blocked_id)
            : model(model)
            , blocked_id(blocked_id)
        {}

        void operator()(const nmos::resource& resource, const nmos::resource& connection_resource, const value& endpoint_staged, slog::base_gate&)
        {
            const bool model_locked = is_model_locked(model);

            std::unique_lock<std::mutex> lock(mutex);
            calls.push_back({ resource.id, endpoint_staged, nmos::fields::endpoint_staged(connection_resource.data), model_locked });
            condition.notify_all();

            if (blocked_id == resource.id)
            {
                // safety net, so that a failing test does not hang
                condition.wait_for(lock, std::chrono::seconds(10), [this] { return released; });
            }
        }

        // wait until the validator has been called for the specified resource the specified number of times
        bool wait_for_calls(const nmos::id& id, size_t count)
        {
            std::unique_lock<std::mutex> lock(mutex);
            return condition.wait_for(lock, std::chrono::seconds(5), [&] { return count <= calls_for(id).size(); });
        }

        std::vector<call> calls_for(const nmos::id& id) const
        {
            std::vector<call> result;
            for (const auto& c : calls) if (id == c.id) result.push_back(c);
            return result;
        }

        std::vector<call> get_calls_for(const nmos::id& id)
        {
            std::lock_guard<std::mutex> lock(mutex);
            return calls_for(id);
        }

        void release()
        {
            std::lock_guard<std::mutex> lock(mutex);
            released = true;
            condition.notify_all();
        }
    };

    struct response
    {
        web::http::status_code code;
        value body;
    };

    // a node with two IS-04/IS-05 RTP receivers and an RTP sender, and its Connection API
    struct test_node
    {
        boost::iostreams::stream<boost::iostreams::null_sink> null_ostream{ boost::iostreams::null_sink() };
        nmos::experimental::log_model log_model;
        nmos::experimental::log_gate gate{ null_ostream, null_ostream, log_model };

        nmos::node_model model;
        const nmos::id a = nmos::make_id();
        const nmos::id b = nmos::make_id();
        const nmos::id sender = nmos::make_id();

        blocking_validator validator{ model, a };
        blocking_resolver resolver{ model };
        web::http::experimental::listener::api_router api;

        // when set, the auto resolver throws, so that activations fail
        std::atomic<bool> fail_activation{ false };
        // when set, the transport file setter throws
        std::atomic<bool> fail_transportfile{ false };
        std::thread activation_thread;

        explicit test_node(nmos::connection_callback_locking locking)
        {
            nmos::insert_node_default_settings(model.settings);
            model.settings[nmos::fields::immediate_activation_max] = value::number(2);

            const auto device_id = nmos::make_id();
            for (const auto& id : { a, b })
            {
                nmos::insert_resource(model.node_resources, nmos::make_receiver(id, device_id, nmos::transports::rtp, {}, model.settings));
                nmos::insert_resource(model.connection_resources, nmos::make_connection_rtp_receiver(id, false));
            }
            nmos::insert_resource(model.node_resources, nmos::make_sender(sender, nmos::make_id(), nmos::transports::rtp, device_id, {}, {}, model.settings));
            nmos::insert_resource(model.connection_resources, nmos::make_connection_rtp_sender(sender, false));

            api = nmos::make_connection_api(model, &nmos::parse_rtp_transport_file, [this](const nmos::resource& resource, const nmos::resource& connection_resource, const value& endpoint_staged, slog::base_gate& gate)
            {
                validator(resource, connection_resource, endpoint_staged, gate);
            }, {}, locking, gate);
            nmos::add_api_finally_handler(api, gate);
        }

        ~test_node()
        {
            // unblock any request that is still waiting, before the model is destroyed
            validator.release();
            resolver.release();
            model.controlled_shutdown();
            if (activation_thread.joinable()) activation_thread.join();
        }

        void start_activation_thread(nmos::connection_callback_locking locking)
        {
            activation_thread = std::thread([this, locking]
            {
                nmos::connection_activation_thread(model, [this](const nmos::resource& resource, const nmos::resource& connection_resource, value& transport_params)
                {
                    if (fail_activation) throw std::runtime_error("activation failed");
                    resolver(resource, connection_resource, transport_params);
                }, [this](const nmos::resource&, const nmos::resource&, value& endpoint_transportfile)
                {
                    if (fail_transportfile) throw std::runtime_error("transport file cannot be made");
                    endpoint_transportfile = value_of({ { nmos::fields::transportfile_data, U("v=0") }, { nmos::fields::transportfile_type, U("application/sdp") } });
                }, {}, {}, locking, gate);
            });
        }

        response bulk(const value& body)
        {
            web::http::http_request req(web::http::methods::POST);
            req.set_request_uri(U("/x-nmos/connection/v1.1/bulk/receivers"));
            req.set_body(body);
            web::http::http_response res;
            api(req, res, {}, {}).wait();
            const auto code = res.status_code();
            return{ code, res.extract_json(true).get() };
        }

        std::future<response> bulk_async(const value& body)
        {
            return std::async(std::launch::async, [this, body] { return bulk(body); });
        }

        response request(const web::http::method& method, const nmos::id& id, const value& body = value::null())
        {
            return request_path(method, utility::string_t(U("/single/")) + (sender == id ? U("senders/") : U("receivers/")) + id + U("/staged"), body);
        }

        response request_path(const web::http::method& method, const utility::string_t& path, const value& body)
        {
            web::http::http_request req(method);
            req.set_request_uri(U("/x-nmos/connection/v1.1") + path);
            if (!body.is_null()) req.set_body(body);
            web::http::http_response res;
            api(req, res, {}, {}).wait();
            const auto code = res.status_code();
            return{ code, res.extract_json(true).get() };
        }

        std::future<response> request_async(const web::http::method& method, const nmos::id& id, const value& body = value::null())
        {
            return std::async(std::launch::async, [this, method, id, body] { return request(method, id, body); });
        }

        value staged(const nmos::id& id)
        {
            auto lock = model.read_lock();
            return nmos::fields::endpoint_staged(nmos::find_resource(model.connection_resources, { id, sender == id ? nmos::types::sender : nmos::types::receiver })->data);
        }

        value active(const nmos::id& id)
        {
            auto lock = model.read_lock();
            return nmos::fields::endpoint_active(nmos::find_resource(model.connection_resources, { id, sender == id ? nmos::types::sender : nmos::types::receiver })->data);
        }

        bool busy()
        {
            auto lock = model.read_lock();
            return !model.busy_connection_resources.empty();
        }

        // wait for every running activation to end
        bool wait_not_busy()
        {
            auto lock = model.read_lock();
            return model.wait_for(lock, bst::chrono::seconds(5), [this] { return model.busy_connection_resources.empty(); });
        }

        void set_immediate_activation_max(int seconds)
        {
            auto lock = model.write_lock();
            model.settings[nmos::fields::immediate_activation_max] = value::number(seconds);
        }

        bool has_abandoned_activation(const nmos::id& id)
        {
            auto lock = model.read_lock();
            const std::pair<nmos::id, nmos::type> id_type{ id, sender == id ? nmos::types::sender : nmos::types::receiver };
            return model.abandoned_immediate_activations.end() != model.abandoned_immediate_activations.find(id_type);
        }
    };

    // a log gate that records any use once it has been closed, i.e. once an application would have destroyed it
    // (it is not destroyed, so that a use can be recorded, rather than be undefined behaviour)
    class closing_gate : public slog::base_gate
    {
    public:
        closing_gate() : closed(false), uses_after_close(0) {}
        virtual ~closing_gate() {}

        virtual bool pertinent(slog::severity) const { record(); return false; }
        virtual void log(const slog::log_message&) const { record(); }

        void close() { closed = true; }
        int get_uses_after_close() const { return uses_after_close; }

    private:
        void record() const { if (closed) ++uses_after_close; }

        std::atomic<bool> closed;
        mutable std::atomic<int> uses_after_close;
    };

    // a node with two IS-04/IS-05 RTP receivers, its Connection API and Node API, and a server with the connection activation thread,
    // which counts the requests in progress, as nmos::experimental::make_node_server does with the IS-05 callbacks without the model lock;
    // as soon as the server has been closed, the gate is closed and the model destroyed, as an application may do
    struct closing_node
    {
        closing_gate gate;

        std::unique_ptr<nmos::node_model> model{ new nmos::node_model };
        const nmos::id a = nmos::make_id();
        const nmos::id b = nmos::make_id();

        blocking_validator validator{ *model, a };
        blocking_resolver resolver{ *model };
        nmos::server server{ *model };

        // the handlers that the listeners of the Connection API and the Node API call for each request
        std::function<void(web::http::http_request)> connection_api;
        std::function<void(web::http::http_request)> node_api;

        explicit closing_node(nmos::connection_callback_locking locking)
        {
            nmos::insert_node_default_settings(model->settings);
            model->settings[nmos::fields::immediate_activation_max] = value::number(2);

            const auto device_id = nmos::make_id();
            for (const auto& id : { a, b })
            {
                nmos::insert_resource(model->node_resources, nmos::make_receiver(id, device_id, nmos::transports::rtp, {}, model->settings));
                nmos::insert_resource(model->connection_resources, nmos::make_connection_rtp_receiver(id, false));
            }

            server.requests_in_progress = std::make_shared<nmos::requests_in_progress>();

            const auto validate = [this](const nmos::resource& resource, const nmos::resource& connection_resource, const value& endpoint_staged, slog::base_gate& gate)
            {
                validator(resource, connection_resource, endpoint_staged, gate);
            };

            auto connection = nmos::make_connection_api(*model, &nmos::parse_rtp_transport_file, validate, {}, locking, gate);
            nmos::add_api_finally_handler(connection, gate);
            connection_api = nmos::details::make_api_listener_handler(connection, server.requests_in_progress, gate);

            auto node = nmos::make_node_api(*model, nmos::make_node_api_target_handler(*model, {}, &nmos::parse_rtp_transport_file, validate, {}, locking), gate);
            nmos::add_api_finally_handler(node, gate);
            node_api = nmos::details::make_api_listener_handler(node, server.requests_in_progress, gate);

            server.thread_functions.push_back([this, locking]
            {
                nmos::connection_activation_thread(*model, [this](const nmos::resource& resource, const nmos::resource& connection_resource, value& transport_params)
                {
                    resolver(resource, connection_resource, transport_params);
                }, {}, {}, {}, locking, gate);
            });
            server.open().wait();
        }

        ~closing_node()
        {
            // unblock any request that is still waiting, and close the server if the test has not
            validator.release();
            resolver.release();
            if (model) server.close().wait();
        }

        // close the server, then close the gate and destroy the model as soon as the server has been closed
        std::future<void> close_async()
        {
            return std::async(std::launch::async, [this]
            {
                server.close().wait();
                gate.close();
                model.reset();
            });
        }

        // send a request to the specified handler, as its listener does, and wait for the response
        std::future<response> send_async(const std::function<void(web::http::http_request)>& handler, const web::http::method& method, const utility::string_t& path, const value& body)
        {
            return std::async(std::launch::async, [&handler, method, path, body]
            {
                web::http::http_request req(method);
                req.set_request_uri(path);
                if (!body.is_null()) req.set_body(body);
                handler(req);
                auto res = req.get_response().get();
                const auto code = res.status_code();
                return response{ code, res.extract_json(true).get() };
            });
        }

        std::future<response> request_async(const web::http::method& method, const nmos::id& id, const value& body = value::null())
        {
            return send_async(connection_api, method, U("/x-nmos/connection/v1.1/single/receivers/") + id + U("/staged"), body);
        }

        std::future<response> bulk_async(const value& body)
        {
            return send_async(connection_api, web::http::methods::POST, U("/x-nmos/connection/v1.1/bulk/receivers"), body);
        }

        std::future<response> target_async(const nmos::id& id, const value& sender)
        {
            return send_async(node_api, web::http::methods::PUT, U("/x-nmos/node/v1.3/receivers/") + id + U("/target"), sender);
        }
    };

    // the debug information of an error response
    utility::string_t debug(const response& res)
    {
        return res.body.at(U("debug")).as_string();
    }

    bool is_enabled(const value& endpoint)
    {
        return nmos::fields::master_enable(endpoint);
    }

    template <typename Future>
    bool ready_within(Future& future, std::chrono::milliseconds duration)
    {
        return std::future_status::ready == future.wait_for(duration);
    }

    const auto enable = value_of({ { nmos::fields::master_enable, true } });
    const auto disable = value_of({ { nmos::fields::master_enable, false } });
    const auto activate_immediate = value_of({ { nmos::fields::activation, value_of({ { nmos::fields::mode, U("activate_immediate") } }) } });
    const auto enable_immediate = value_of({ { nmos::fields::master_enable, true }, { nmos::fields::activation, value_of({ { nmos::fields::mode, U("activate_immediate") } }) } });
    const auto disable_immediate = value_of({ { nmos::fields::master_enable, false }, { nmos::fields::activation, value_of({ { nmos::fields::mode, U("activate_immediate") } }) } });
    // a scheduled activation, 200 ms after the request
    const auto enable_scheduled = value_of({ { nmos::fields::master_enable, true }, { nmos::fields::activation, value_of({ { nmos::fields::mode, U("activate_scheduled_relative") }, { nmos::fields::requested_time, U("0:200000000") } }) } });

    value bulk_item(const nmos::id& id, const value& params)
    {
        return value_of({ { nmos::fields::id, id }, { nmos::fields::params, params } });
    }

    // the status codes of the items of a bulk response
    std::vector<int> codes(const response& res)
    {
        std::vector<int> result;
        for (const auto& item : res.body.as_array()) result.push_back(item.at(U("code")).as_integer());
        return result;
    }
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionApiPatchWithoutModelLock)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);

    // the validator of receiver A blocks
    auto patch_a = node.request_async(web::http::methods::PATCH, node.a, enable);
    BST_REQUIRE(node.validator.wait_for_calls(node.a, 1));
    BST_REQUIRE(!node.validator.get_calls_for(node.a).at(0).model_locked);

    // requests for receiver B complete at once
    auto get_b = node.request_async(web::http::methods::GET, node.b);
    BST_REQUIRE(ready_within(get_b, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, get_b.get().code);

    auto patch_b = node.request_async(web::http::methods::PATCH, node.b, enable);
    BST_REQUIRE(ready_within(patch_b, at_once));
    const auto patched_b = patch_b.get();
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patched_b.code);
    BST_REQUIRE(nmos::fields::master_enable(patched_b.body));

    // a GET of receiver A's /staged returns the old value at once
    auto get_a = node.request_async(web::http::methods::GET, node.a);
    BST_REQUIRE(ready_within(get_a, at_once));
    const auto got_a = get_a.get();
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, got_a.code);
    BST_REQUIRE(!nmos::fields::master_enable(got_a.body));

    // a second PATCH of receiver A waits until the first is done
    auto patch_a_again = node.request_async(web::http::methods::PATCH, node.a, disable);
    BST_REQUIRE(!ready_within(patch_a_again, a_while));
    BST_REQUIRE(!ready_within(patch_a, std::chrono::milliseconds(0)));
    BST_REQUIRE_EQUAL(1, node.validator.get_calls_for(node.a).size());

    node.validator.release();

    BST_REQUIRE(ready_within(patch_a, at_once));
    const auto patched_a = patch_a.get();
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patched_a.code);
    BST_REQUIRE(nmos::fields::master_enable(patched_a.body));

    BST_REQUIRE(ready_within(patch_a_again, at_once));
    const auto patched_a_again = patch_a_again.get();
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patched_a_again.code);
    BST_REQUIRE(!nmos::fields::master_enable(patched_a_again.body));

    // the second PATCH was validated after the first was written
    const auto calls_a = node.validator.get_calls_for(node.a);
    BST_REQUIRE_EQUAL(2, calls_a.size());
    BST_REQUIRE(nmos::fields::master_enable(calls_a.at(1).connection_resource_staged));
    const auto staged_a = node.staged(node.a);
    BST_REQUIRE(!nmos::fields::master_enable(staged_a));

    auto lock = node.model.read_lock();
    BST_REQUIRE(node.model.busy_connection_resources.empty());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionApiPatchWithoutModelLockResourceRemoved)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);

    auto patch_a = node.request_async(web::http::methods::PATCH, node.a, enable);
    BST_REQUIRE(node.validator.wait_for_calls(node.a, 1));

    // receiver A is removed while its PATCH is being validated
    {
        auto lock = node.model.write_lock();
        nmos::erase_resource(node.model.connection_resources, node.a);
    }

    node.validator.release();

    BST_REQUIRE(ready_within(patch_a, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::InternalError, patch_a.get().code);

    auto lock = node.model.read_lock();
    BST_REQUIRE(node.model.busy_connection_resources.empty());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionApiPatchWithoutModelLockResourceChanged)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);

    auto patch_a = node.request_async(web::http::methods::PATCH, node.a, enable);
    BST_REQUIRE(node.validator.wait_for_calls(node.a, 1));

    // receiver A's /staged is changed while its PATCH is being validated
    {
        auto lock = node.model.write_lock();
        nmos::modify_resource(node.model.connection_resources, node.a, [](nmos::resource& connection_resource)
        {
            auto& staged = nmos::fields::endpoint_staged(connection_resource.data);
            staged[nmos::fields::transport_params][0][nmos::fields::destination_port] = value::number(5010);
            connection_resource.data[nmos::fields::version] = value::string(nmos::make_version());
        });
    }

    node.validator.release();

    BST_REQUIRE(ready_within(patch_a, at_once));
    const auto patched_a = patch_a.get();
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patched_a.code);

    // the PATCH was validated again, from the changed resource, and applied to it
    const auto calls_a = node.validator.get_calls_for(node.a);
    BST_REQUIRE_EQUAL(2, calls_a.size());
    BST_REQUIRE_EQUAL(5010, nmos::fields::destination_port(nmos::fields::transport_params(calls_a.at(1).connection_resource_staged).at(0)).as_integer());
    BST_REQUIRE_EQUAL(5010, nmos::fields::destination_port(nmos::fields::transport_params(calls_a.at(1).endpoint_staged).at(0)).as_integer());

    const auto staged_a = node.staged(node.a);
    BST_REQUIRE(nmos::fields::master_enable(staged_a));
    BST_REQUIRE_EQUAL(5010, nmos::fields::destination_port(nmos::fields::transport_params(staged_a).at(0)).as_integer());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionApiPatchWithModelLock)
{
    test_node node(nmos::connection_callback_locking::with_model_lock);

    auto patch_a = node.request_async(web::http::methods::PATCH, node.a, enable);
    BST_REQUIRE(node.validator.wait_for_calls(node.a, 1));

    // the validator is called with the model lock held, as before
    BST_REQUIRE(node.validator.get_calls_for(node.a).at(0).model_locked);

    // so requests for receiver B wait too
    auto get_b = node.request_async(web::http::methods::GET, node.b);
    BST_REQUIRE(!ready_within(get_b, a_while));

    node.validator.release();

    BST_REQUIRE(ready_within(patch_a, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patch_a.get().code);
    BST_REQUIRE(ready_within(get_b, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, get_b.get().code);

    auto lock = node.model.read_lock();
    BST_REQUIRE(node.model.busy_connection_resources.empty());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testNodeApiTargetWithoutModelLock)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);

    // the Node API /target handler uses the same implementation as PATCH /staged
    auto target = nmos::make_node_api_target_handler(node.model, {}, &nmos::parse_rtp_transport_file, [&node](const nmos::resource& resource, const nmos::resource& connection_resource, const value& endpoint_staged, slog::base_gate& gate)
    {
        node.validator(resource, connection_resource, endpoint_staged, gate);
    }, {}, nmos::connection_callback_locking::without_model_lock);

    // an empty sender means disconnect, which is an immediate activation
    auto disconnect_a = std::async(std::launch::async, [&] { target(node.a, value::object(), node.gate).wait(); });
    BST_REQUIRE(node.validator.wait_for_calls(node.a, 1));
    BST_REQUIRE(!node.validator.get_calls_for(node.a).at(0).model_locked);

    // requests for receiver B complete at once
    auto get_b = node.request_async(web::http::methods::GET, node.b);
    BST_REQUIRE(ready_within(get_b, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, get_b.get().code);

    node.validator.release();

    // without an activation thread, the immediate activation is not processed, and the handler gives up after immediate_activation_max,
    // but the patch was staged
    BST_REQUIRE(ready_within(disconnect_a, std::chrono::seconds(10)));
    BST_REQUIRE_EQUAL(1, node.validator.get_calls_for(node.a).size());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionApiBulkWithoutModelLock)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);

    const auto unknown = nmos::make_id();
    auto bulk = node.bulk_async(value_of({ bulk_item(node.a, enable), bulk_item(node.b, enable), bulk_item(unknown, enable) }));

    // while the first item is validated, the model lock is released, so requests for other receivers complete at once
    BST_REQUIRE(node.validator.wait_for_calls(node.a, 1));
    BST_REQUIRE(!node.validator.get_calls_for(node.a).at(0).model_locked);

    auto get_b = node.request_async(web::http::methods::GET, node.b);
    BST_REQUIRE(ready_within(get_b, at_once));
    const auto got_b = get_b.get();
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, got_b.code);
    BST_REQUIRE(!nmos::fields::master_enable(got_b.body));

    node.validator.release();

    // each item is validated, and has its own result
    BST_REQUIRE(ready_within(bulk, at_once));
    const auto bulked = bulk.get();
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, bulked.code);
    BST_REQUIRE((std::vector<int>{ 200, 200, 404 }) == codes(bulked));
    BST_REQUIRE_EQUAL(1, node.validator.get_calls_for(node.a).size());
    BST_REQUIRE_EQUAL(1, node.validator.get_calls_for(node.b).size());

    const auto staged_a = node.staged(node.a);
    const auto staged_b = node.staged(node.b);
    BST_REQUIRE(nmos::fields::master_enable(staged_a));
    BST_REQUIRE(nmos::fields::master_enable(staged_b));
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionApiPatchWithoutModelLockShutdown)
{
    closing_node node(nmos::connection_callback_locking::without_model_lock);

    // the patch validator of receiver A blocks, without the model lock
    auto patch_a = node.request_async(web::http::methods::PATCH, node.a, enable);
    BST_REQUIRE(node.validator.wait_for_calls(node.a, 1));

    // closing the server waits for the request
    auto close = node.close_async();
    BST_REQUIRE(!ready_within(close, a_while));
    BST_REQUIRE(!ready_within(patch_a, std::chrono::milliseconds(0)));

    node.validator.release();

    // the request ends, including its response, then the server is closed, and the gate closed and the model destroyed
    BST_REQUIRE(ready_within(close, at_once));
    BST_REQUIRE(ready_within(patch_a, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patch_a.get().code);

    // nothing has used the gate since then
    BST_REQUIRE_EQUAL(0, node.gate.get_uses_after_close());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionApiBulkWithoutModelLockShutdown)
{
    closing_node node(nmos::connection_callback_locking::without_model_lock);

    // the patch validator of the first item, receiver A, blocks, without the model lock
    auto bulk = node.bulk_async(value_of({ bulk_item(node.a, enable), bulk_item(node.b, enable) }));
    BST_REQUIRE(node.validator.wait_for_calls(node.a, 1));

    // closing the server waits for the request
    auto close = node.close_async();
    BST_REQUIRE(!ready_within(close, a_while));

    node.validator.release();

    BST_REQUIRE(ready_within(close, at_once));
    BST_REQUIRE(ready_within(bulk, at_once));

    // the item that was being validated is staged, but the later item is rejected, without calling the validator
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, bulk.get().code);
    BST_REQUIRE(node.validator.get_calls_for(node.b).empty());

    // nothing has used the gate since the server was closed
    BST_REQUIRE_EQUAL(0, node.gate.get_uses_after_close());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testNodeApiTargetWithoutModelLockShutdown)
{
    closing_node node(nmos::connection_callback_locking::without_model_lock);

    // an empty sender means disconnect; the patch validator of receiver A blocks, without the model lock
    auto disconnect_a = node.target_async(node.a, value::object());
    BST_REQUIRE(node.validator.wait_for_calls(node.a, 1));

    // closing the server waits for the request
    auto close = node.close_async();
    BST_REQUIRE(!ready_within(close, a_while));

    node.validator.release();

    BST_REQUIRE(ready_within(close, at_once));
    BST_REQUIRE(ready_within(disconnect_a, at_once));

    // the immediate activation cannot be done, since the server has been closed
    BST_REQUIRE_EQUAL(web::http::status_codes::InternalError, disconnect_a.get().code);

    // nothing has used the gate since then
    BST_REQUIRE_EQUAL(0, node.gate.get_uses_after_close());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionApiBulkSameIdTwice)
{
    for (const auto locking : { nmos::connection_callback_locking::with_model_lock, nmos::connection_callback_locking::without_model_lock })
    {
        test_node node(locking);
        node.validator.release();
        node.start_activation_thread(locking);

        // an immediate activation, then another item for the same receiver, in the same bulk request
        const auto bulked = node.bulk(value_of({ bulk_item(node.a, activate_immediate), bulk_item(node.a, enable) }));
        BST_REQUIRE_EQUAL(web::http::status_codes::OK, bulked.code);
        BST_REQUIRE((std::vector<int>{ 200, 400 }) == codes(bulked));
    }
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionApiBulkSameIdTwiceAfterFailedActivation)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);
    node.fail_activation = true;
    node.start_activation_thread(nmos::connection_callback_locking::without_model_lock);

    // the validator of the second item blocks, so that the immediate activation of the first item
    // is processed, and fails, before the third item, for the same receiver as the first, is handled
    node.validator.blocked_id = node.b;
    auto bulk = node.bulk_async(value_of({ bulk_item(node.a, activate_immediate), bulk_item(node.b, enable), bulk_item(node.a, enable) }));
    BST_REQUIRE(node.validator.wait_for_calls(node.b, 1));

    // wait for the failed activation to clear the pending immediate activation of receiver A
    bool activation_failed = false;
    for (int i = 0; i < 50 && !activation_failed; ++i)
    {
        activation_failed = nmos::fields::mode(nmos::fields::activation(node.staged(node.a))).is_null();
        if (!activation_failed) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    BST_REQUIRE(activation_failed);

    node.validator.release();

    // the third item is still identified as the same receiver as the first
    BST_REQUIRE(ready_within(bulk, at_once));
    const auto bulked = bulk.get();
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, bulked.code);
    BST_REQUIRE((std::vector<int>{ 500, 200, 400 }) == codes(bulked));
    BST_REQUIRE_EQUAL(1, node.validator.get_calls_for(node.a).size());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionActivationWithoutModelLockImmediate)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);
    node.validator.release();
    node.resolver.blocked_ids = { node.a };
    node.start_activation_thread(nmos::connection_callback_locking::without_model_lock);

    // the auto resolver of receiver A blocks, without the model lock
    auto patch_a = node.request_async(web::http::methods::PATCH, node.a, enable_immediate);
    BST_REQUIRE(node.resolver.wait_for_calls(node.a, 1));
    BST_REQUIRE(!node.resolver.get_calls_for(node.a).at(0).model_locked);

    // requests for receiver B complete at once
    auto get_b = node.request_async(web::http::methods::GET, node.b);
    BST_REQUIRE(ready_within(get_b, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, get_b.get().code);

    auto patch_b = node.request_async(web::http::methods::PATCH, node.b, enable);
    BST_REQUIRE(ready_within(patch_b, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patch_b.get().code);

    // receiver A's /active is still the old one
    BST_REQUIRE(!is_enabled(node.active(node.a)));

    // a PATCH of receiver A waits until the activation is done
    auto patch_a_again = node.request_async(web::http::methods::PATCH, node.a, disable);
    BST_REQUIRE(!ready_within(patch_a_again, a_while));
    BST_REQUIRE(!ready_within(patch_a, std::chrono::milliseconds(0)));

    node.resolver.release();

    BST_REQUIRE(ready_within(patch_a, at_once));
    const auto patched_a = patch_a.get();
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patched_a.code);
    BST_REQUIRE(!nmos::fields::activation_time(nmos::fields::activation(patched_a.body)).is_null());
    BST_REQUIRE(is_enabled(node.active(node.a)));

    BST_REQUIRE(ready_within(patch_a_again, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patch_a_again.get().code);

    BST_REQUIRE(!node.busy());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionActivationWithoutModelLockScheduled)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);
    node.validator.release();
    node.resolver.blocked_ids = { node.a };
    node.start_activation_thread(nmos::connection_callback_locking::without_model_lock);

    auto scheduled = node.request(web::http::methods::PATCH, node.a, enable_scheduled);
    BST_REQUIRE_EQUAL(web::http::status_codes::Accepted, scheduled.code);

    // the auto resolver of receiver A blocks, without the model lock, when the scheduled activation is due
    BST_REQUIRE(node.resolver.wait_for_calls(node.a, 1));
    BST_REQUIRE(!node.resolver.get_calls_for(node.a).at(0).model_locked);

    // requests for receiver B complete at once
    auto get_b = node.request_async(web::http::methods::GET, node.b);
    BST_REQUIRE(ready_within(get_b, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, get_b.get().code);

    auto patch_b = node.request_async(web::http::methods::PATCH, node.b, enable);
    BST_REQUIRE(ready_within(patch_b, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patch_b.get().code);

    // a PATCH of receiver A waits until the activation is done (and then is no longer locked by the scheduled activation)
    auto patch_a = node.request_async(web::http::methods::PATCH, node.a, disable);
    BST_REQUIRE(!ready_within(patch_a, a_while));

    node.resolver.release();

    BST_REQUIRE(ready_within(patch_a, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patch_a.get().code);

    const auto active_a = node.active(node.a);
    BST_REQUIRE(nmos::fields::master_enable(active_a));
    const auto staged_a = node.staged(node.a);
    BST_REQUIRE(nmos::fields::mode(nmos::fields::activation(staged_a)).is_null());

    BST_REQUIRE(!node.busy());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionActivationWithoutModelLockConcurrent)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);
    node.validator.release();
    node.resolver.blocked_ids = { node.a, node.b };
    node.start_activation_thread(nmos::connection_callback_locking::without_model_lock);

    auto patch_a = node.request_async(web::http::methods::PATCH, node.a, enable_immediate);
    auto patch_b = node.request_async(web::http::methods::PATCH, node.b, enable_immediate);

    // both activations are in progress at the same time, rather than one after the other
    BST_REQUIRE(node.resolver.wait_for_calls(node.a, 1));
    BST_REQUIRE(node.resolver.wait_for_calls(node.b, 1));

    node.resolver.release();

    BST_REQUIRE(ready_within(patch_a, at_once));
    BST_REQUIRE(ready_within(patch_b, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patch_a.get().code);
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patch_b.get().code);

    const auto active_a = node.active(node.a);
    const auto active_b = node.active(node.b);
    BST_REQUIRE(nmos::fields::master_enable(active_a));
    BST_REQUIRE(nmos::fields::master_enable(active_b));

    BST_REQUIRE(!node.busy());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionActivationWithoutModelLockFailed)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);
    node.validator.release();
    node.resolver.failed_ids = { node.a };
    node.start_activation_thread(nmos::connection_callback_locking::without_model_lock);

    const auto active_before = node.active(node.a);

    // "If there is an error condition that means `auto` cannot be resolved, the active transport parameters must not change"
    const auto patched_a = node.request(web::http::methods::PATCH, node.a, enable_immediate);
    BST_REQUIRE_EQUAL(web::http::status_codes::InternalError, patched_a.code);
    BST_REQUIRE_EQUAL(active_before, node.active(node.a));

    const auto staged_a = node.staged(node.a);
    BST_REQUIRE(nmos::fields::mode(nmos::fields::activation(staged_a)).is_null());

    // and the receiver can be activated again
    node.resolver.failed_ids.clear();
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, node.request(web::http::methods::PATCH, node.a, enable_immediate).code);
    BST_REQUIRE(is_enabled(node.active(node.a)));

    BST_REQUIRE(!node.busy());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionActivationWithoutModelLockTransportFileFailed)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);
    node.validator.release();
    node.fail_transportfile = true;
    node.start_activation_thread(nmos::connection_callback_locking::without_model_lock);

    const auto active_before = node.active(node.sender);

    // without the model lock, the transport file is set before the active transport parameters are changed, so a failure prevents activation
    const auto patched = node.request(web::http::methods::PATCH, node.sender, enable_immediate);
    BST_REQUIRE_EQUAL(web::http::status_codes::InternalError, patched.code);
    BST_REQUIRE_EQUAL(active_before, node.active(node.sender));

    node.fail_transportfile = false;
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, node.request(web::http::methods::PATCH, node.sender, enable_immediate).code);
    BST_REQUIRE(is_enabled(node.active(node.sender)));

    BST_REQUIRE(!node.busy());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionActivationWithoutModelLockAbandoned)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);
    node.set_immediate_activation_max(1);
    node.validator.release();
    node.resolver.blocked_ids = { node.a };
    node.start_activation_thread(nmos::connection_callback_locking::without_model_lock);

    const auto active_before = node.active(node.a);

    // the auto resolver of receiver A blocks for longer than immediate_activation_max, so the PATCH stops waiting for the activation
    const auto patched_a = node.request(web::http::methods::PATCH, node.a, enable_immediate);
    BST_REQUIRE_EQUAL(web::http::status_codes::InternalError, patched_a.code);
    BST_REQUIRE_EQUAL(U("timed out waiting for in-flight immediate activation to complete"), debug(patched_a));
    BST_REQUIRE_EQUAL(active_before, node.active(node.a));
    BST_REQUIRE(node.busy());

    node.resolver.release();
    BST_REQUIRE(node.wait_not_busy());

    // the activation ends cleanly nevertheless: /active has the new parameters, which the callbacks applied,
    // and the staged activation is back to null
    BST_REQUIRE(is_enabled(node.active(node.a)));
    const auto staged_activation = nmos::fields::activation(node.staged(node.a));
    BST_REQUIRE(nmos::fields::mode(staged_activation).is_null());
    BST_REQUIRE(nmos::fields::requested_time(staged_activation).is_null());
    BST_REQUIRE(nmos::fields::activation_time(staged_activation).is_null());
    BST_REQUIRE(!node.has_abandoned_activation(node.a));

    // and receiver A can be activated again at once
    auto patch_a_again = node.request_async(web::http::methods::PATCH, node.a, disable_immediate);
    BST_REQUIRE(ready_within(patch_a_again, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patch_a_again.get().code);
    BST_REQUIRE(!is_enabled(node.active(node.a)));

    BST_REQUIRE(!node.busy());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionActivationWithoutModelLockAbandonedFailed)
{
    test_node node(nmos::connection_callback_locking::without_model_lock);
    node.set_immediate_activation_max(1);
    node.validator.release();
    node.resolver.blocked_ids = { node.a };
    node.resolver.failed_ids = { node.a };
    node.start_activation_thread(nmos::connection_callback_locking::without_model_lock);

    const auto active_before = node.active(node.a);

    // the auto resolver of receiver A blocks for longer than immediate_activation_max, then throws
    const auto patched_a = node.request(web::http::methods::PATCH, node.a, enable_immediate);
    BST_REQUIRE_EQUAL(web::http::status_codes::InternalError, patched_a.code);
    BST_REQUIRE_EQUAL(U("timed out waiting for in-flight immediate activation to complete"), debug(patched_a));

    node.resolver.release();
    BST_REQUIRE(node.wait_not_busy());

    // "If there is an error condition that means `auto` cannot be resolved, the active transport parameters must not change"
    BST_REQUIRE_EQUAL(active_before, node.active(node.a));
    const auto staged_activation = nmos::fields::activation(node.staged(node.a));
    BST_REQUIRE(nmos::fields::mode(staged_activation).is_null());
    BST_REQUIRE(nmos::fields::requested_time(staged_activation).is_null());
    BST_REQUIRE(nmos::fields::activation_time(staged_activation).is_null());
    BST_REQUIRE(!node.has_abandoned_activation(node.a));

    // and receiver A can be activated again at once
    node.resolver.failed_ids.clear();
    auto patch_a_again = node.request_async(web::http::methods::PATCH, node.a, enable_immediate);
    BST_REQUIRE(ready_within(patch_a_again, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patch_a_again.get().code);
    BST_REQUIRE(is_enabled(node.active(node.a)));

    BST_REQUIRE(!node.busy());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionActivationWithoutModelLockShutdown)
{
    closing_node node(nmos::connection_callback_locking::without_model_lock);
    node.validator.release();
    node.resolver.blocked_ids = { node.a };

    // the auto resolver of receiver A blocks, without the model lock
    auto patch_a = node.request_async(web::http::methods::PATCH, node.a, enable_immediate);
    BST_REQUIRE(node.resolver.wait_for_calls(node.a, 1));

    // a GET of /staged waits for the in-flight immediate activation
    auto get_a = node.request_async(web::http::methods::GET, node.a);
    BST_REQUIRE(!ready_within(get_a, a_while));

    // closing the server waits for the activation
    auto close = node.close_async();
    BST_REQUIRE(!ready_within(close, a_while));

    node.resolver.release();

    // the activation and the requests end, then the server is closed and the model destroyed, after which nothing may touch the model
    BST_REQUIRE(ready_within(close, at_once));
    BST_REQUIRE(ready_within(patch_a, at_once));
    BST_REQUIRE(ready_within(get_a, at_once));

    // the requests stopped waiting for the activation when the server was closed
    BST_REQUIRE_EQUAL(web::http::status_codes::InternalError, patch_a.get().code);
    BST_REQUIRE_EQUAL(web::http::status_codes::InternalError, get_a.get().code);

    // nothing has used the gate since then
    BST_REQUIRE_EQUAL(0, node.gate.get_uses_after_close());
}

////////////////////////////////////////////////////////////////////////////////////////////
BST_TEST_CASE(testConnectionActivationWithModelLock)
{
    test_node node(nmos::connection_callback_locking::with_model_lock);
    node.validator.release();
    node.resolver.blocked_ids = { node.a };
    node.start_activation_thread(nmos::connection_callback_locking::with_model_lock);

    auto patch_a = node.request_async(web::http::methods::PATCH, node.a, enable_immediate);
    BST_REQUIRE(node.resolver.wait_for_calls(node.a, 1));

    // the auto resolver is called with the model lock held, as before
    BST_REQUIRE(node.resolver.get_calls_for(node.a).at(0).model_locked);

    // so requests for receiver B wait too
    auto get_b = node.request_async(web::http::methods::GET, node.b);
    BST_REQUIRE(!ready_within(get_b, a_while));

    node.resolver.release();

    BST_REQUIRE(ready_within(patch_a, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, patch_a.get().code);
    BST_REQUIRE(ready_within(get_b, at_once));
    BST_REQUIRE_EQUAL(web::http::status_codes::OK, get_b.get().code);
    BST_REQUIRE(is_enabled(node.active(node.a)));
}
