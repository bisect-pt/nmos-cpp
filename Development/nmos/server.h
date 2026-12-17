#ifndef NMOS_SERVER_H
#define NMOS_SERVER_H

#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include "cpprest/api_router.h"
#include "cpprest/http_listener.h"
#include "nmos/websockets.h"

namespace nmos
{
    struct base_model;

    typedef std::pair<utility::string_t, int> host_port;

    // Counts the HTTP requests in progress, from when a listener calls its handler until the API has finished with the request,
    // i.e. after the response has been sent, see nmos::server::requests_in_progress and nmos::make_api_listener
    class requests_in_progress
    {
    public:
        requests_in_progress() : count(0) {}

        requests_in_progress(const requests_in_progress&) = delete;
        requests_in_progress& operator=(const requests_in_progress&) = delete;

        // count a request that has started
        void begin();
        // count a request that has ended
        void end();
        // wait until no request is in progress
        void wait();

    private:
        std::mutex mutex;
        std::condition_variable condition;
        std::size_t count;
    };

    // A server consists of the APIs and behaviours required to implement one or more NMOS Specifications
    // on top of an NMOS data model
    struct server
    {
        // server is constructed with a model only so that it can signal controlled shutdown on close
        server(nmos::base_model& model);

        nmos::base_model& model;

        // HTTP APIs
        std::map<host_port, web::http::experimental::listener::api_router> api_routers;
        std::vector<web::http::experimental::listener::http_listener> http_listeners;

        // WebSocket APIs
        std::map<host_port, std::pair<web::websockets::experimental::listener::websocket_listener_handlers, nmos::websockets>> ws_handlers;
        std::vector<web::websockets::experimental::listener::websocket_listener> ws_listeners;

        // Server behaviours
        std::vector<std::function<void()>> thread_functions;

        // Requests in progress
        // When set, close() waits, once the listeners have been closed and shutdown has been signalled, for the requests counted by it
        // to end, before it joins the threads, so that no request uses the model, the log gate or the callbacks once close() has returned.
        // The requests of a listener are counted when it is made with this, see nmos::make_api_listener.
        // When null (the default), close() does not wait for requests.
        std::shared_ptr<nmos::requests_in_progress> requests_in_progress;

        pplx::task<void> open();
        pplx::task<void> close();

    private:
        // Threads are started and stopped (created and joined) on open and close respectively
        std::vector<std::thread> threads;

        void start_threads();
        void stop_threads();

        pplx::task<void> open_listeners();
        pplx::task<void> close_listeners();
    };

    // RAII helper for server sessions
    typedef pplx::open_close_guard<server> server_guard;
}

#endif
