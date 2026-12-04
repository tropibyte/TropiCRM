// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

#include "http/server.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <thread>

#include "util/log.hpp"
#include "util/strutil.hpp"

namespace tcrm::http {
namespace {

// How long the accept thread waits for a connection before re-checking
// running_. Bounds how long stop() takes on platforms where shutting the
// listener down doesn't wake a waiting thread.
constexpr int kAcceptPollMs = 200;
// Likewise for a worker waiting on a connection for request bytes.
constexpr int kConnPollMs = 200;

Response error_response(int status, const std::string& message) {
    json::Value body = json::Value::array();
    json::Value err = json::Value::object();
    err.set("errorCode", status == 413 ? "REQUEST_TOO_LARGE" : status == 408 ? "REQUEST_TIMEOUT" : "BAD_REQUEST");
    err.set("message", message);
    body.push_back(std::move(err));
    Response r = Response::json(status, body);
    r.close_connection = true;
    return r;
}

}  // namespace

Server::Server(ServerOptions options, Handler handler) : options_(std::move(options)), handler_(std::move(handler)) {
    if (options_.read_timeout_ms <= 0) options_.read_timeout_ms = ServerOptions().read_timeout_ms;
}

Server::~Server() {
    stop();
}

bool Server::start(std::string* error) {
    if (running_) return true;
    if (!net::initialize()) {
        if (error) *error = "socket library failed to initialize";
        return false;
    }
    listener_ = net::listen_tcp(options_.host, options_.port, 128, error, &bound_port_);
    if (!listener_.valid()) return false;
    pool_ = std::make_unique<ThreadPool>(options_.workers, "http");
    running_ = true;
    accept_thread_ = std::thread([this] { accept_loop(); });
    log::info("http", "listening on ", options_.host, ":", bound_port_, " with ", options_.workers, " workers");
    return true;
}

void Server::stop() {
    if (!running_.exchange(false)) return;
    // Wake the accept thread (on Linux this makes poll/accept return at
    // once; elsewhere it sees running_ == false within kAcceptPollMs), and
    // close the listener only after that thread has exited. Closing it
    // while accept_loop() may still be reading its descriptor is a data
    // race, and the descriptor number could be reused by another socket.
    listener_.shutdown_both();
    if (accept_thread_.joinable()) accept_thread_.join();
    listener_.close();
    {
        // Wake workers blocked reading from (or writing to) clients. A
        // connection that registers after this sees running_ == false.
        std::lock_guard<std::mutex> lock(connections_mu_);
        for (net::Socket* s : open_connections_) s->shutdown_both();
    }
    if (pool_) pool_->shutdown();
    log::info("http", "stopped after ", requests_.load(), " requests");
}

void Server::accept_loop() {
    while (running_) {
        // Wait with a timeout instead of blocking in accept() so that stop()
        // never has to close the listener underneath this thread to wake it.
        const int ready = net::wait_readable(listener_, kAcceptPollMs);
        if (ready == 0) continue;
        if (ready < 0) {
            // Shouldn't happen on a valid listener; avoid spinning if it does.
            std::this_thread::sleep_for(std::chrono::milliseconds(kAcceptPollMs));
            continue;
        }
        std::string remote;
        net::Socket conn = net::accept_connection(listener_, &remote);
        if (!conn.valid()) {
            if (!running_) break;
            continue;
        }
        ++connections_;
        conn.set_nodelay(true);
        auto shared = std::make_shared<net::Socket>(std::move(conn));
        const bool queued = pool_->submit([this, shared, remote] { serve(std::move(*shared), remote); });
        if (!queued) {
            shared->send_all(error_response(503, "server is shutting down").serialize(false));
        }
    }
}

void Server::serve(net::Socket sock, std::string remote) {
    struct Registration {
        Server& server;
        net::Socket* sock;
        Registration(Server& s, net::Socket* k) : server(s), sock(k) {
            std::lock_guard<std::mutex> lock(server.connections_mu_);
            server.open_connections_.insert(sock);
        }
        ~Registration() {
            std::lock_guard<std::mutex> lock(server.connections_mu_);
            server.open_connections_.erase(sock);
        }
    } registration(*this, &sock);
    sock.set_send_timeout(options_.read_timeout_ms);
    // A safety net only: recv() is called once poll says the socket is
    // readable, so it doesn't normally block.
    sock.set_recv_timeout(options_.read_timeout_ms);

    RequestParser parser(options_.limits);
    std::string buffer;
    char chunk[16 * 1024];
    size_t served = 0;
    while (running_) {
        // Without a deadline an idle or trickling client held this worker
        // (and stop()) forever.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(options_.read_timeout_ms);
        RequestParser::Result r = parser.parse(buffer);
        while (r == RequestParser::Result::NeedMore) {
            // Wait in short slices, re-checking running_ in between, rather
            // than blocking in recv() until the deadline: stop() shuts the
            // socket down, which wakes a blocked recv() on Linux but not on
            // every platform (Winsock leaves it blocked), and an idle
            // keep-alive connection would then hold stop() for up to
            // read_timeout_ms.
            long n = -1;
            bool timed_out = false;
            while (running_) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      deadline - std::chrono::steady_clock::now())
                                      .count();
                if (left <= 0) {
                    timed_out = true;
                    break;
                }
                const int ready = net::wait_readable(sock, static_cast<int>(std::min<long long>(left, kConnPollMs)));
                if (ready == 0) continue;
                // Readable (data, end of stream or a pending error) or poll
                // failed; either way recv() returns promptly.
                n = ready > 0 ? sock.recv(chunk, sizeof chunk) : -1;
                break;
            }
            if (n <= 0) {
                // Closed, reset, shut down by stop(), or out of time. Tell a
                // client that was mid-request why.
                if (timed_out && !buffer.empty() && running_) {
                    sock.send_all(error_response(408, "request timeout").serialize(false));
                }
                return;
            }
            buffer.append(chunk, static_cast<size_t>(n));
            r = parser.parse(buffer);
        }
        if (r == RequestParser::Result::Error) {
            sock.send_all(error_response(parser.error_status(), parser.error_message()).serialize(false));
            return;
        }

        Request req = parser.take();
        req.remote_addr = remote;
        req.request_id = "req-" + std::to_string(next_request_id_.fetch_add(1));
        const bool head = req.method == Method::Head;
        Response resp;
        try {
            resp = handler_(req);
        } catch (const std::exception& e) {
            log::error("http", req.request_id, " unhandled exception: ", e.what());
            resp = error_response(500, "internal server error");
        }
        ++served;
        ++requests_;
        if (!req.keep_alive() || served >= options_.max_requests_per_connection) resp.close_connection = true;
        if (!resp.headers.has("X-Request-Id")) resp.headers.set("X-Request-Id", req.request_id);
        if (!sock.send_all(resp.serialize(head))) return;
        if (resp.close_connection) {
            sock.shutdown_both();
            return;
        }
    }
}

}  // namespace tcrm::http
