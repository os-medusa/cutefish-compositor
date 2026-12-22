// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "auth/greetd_backend.h"
#include "core/main_loop.h"
#include "base/event_loop.h"
#include "base/i18n.h"
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using cutefish::i18n::tr;

namespace cutefish::auth {

namespace {

base::json::Value stringArray(const std::vector<std::string> &strings)
{
    base::json::Value::Array array;
    for (const std::string &string : strings)
        array.emplace_back(string);
    return base::json::Value(std::move(array));
}

} // namespace

GreetdBackend::GreetdBackend()
    : m_loop(*core::mainLoop())
    , m_timeout(&m_loop)
{
    m_timeout.setSingleShot(true);
    m_timeout.onTimeout = [this] {
        connectionFailed();
    };
}

GreetdBackend::~GreetdBackend()
{
    if (m_sessionOpen && m_phase != Phase::Complete)
        send(base::json::Value::object({{"type", "cancel_session"}}));
    closeSocket();
}

void GreetdBackend::start()
{
    // Connect on a deliberate attempt so a service outage is recoverable.
}

bool GreetdBackend::connectSocket()
{
    const char *path = getenv("GREETD_SOCK");
    sockaddr_un address {};
    if (!path || !*path || strlen(path) >= sizeof(address.sun_path))
        return false;
    m_socket = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, path);
    if (m_socket < 0
        || connect(m_socket, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
        closeSocket();
        return false;
    }
    m_watch = m_loop.watch(m_socket, EPOLLIN, [this](uint32_t events) {
        if (events & EPOLLOUT)
            flush();
        if (m_socket >= 0 && (events & (EPOLLIN | EPOLLHUP | EPOLLERR)))
            readResponses();
    });
    if (!m_watch) {
        closeSocket();
        return false;
    }
    return true;
}

void GreetdBackend::authenticate(const std::string &userName, Secret)
{
    if (m_phase == Phase::Authenticating || m_phase == Phase::Starting
        || m_phase == Phase::Complete)
        return;
    if (userName.empty()) {
        fail();
        return;
    }
    if (m_socket < 0 && !connectSocket()) {
        connectionFailed();
        return;
    }
    m_userName = userName;
    m_retry = true;
    if (m_phase == Phase::Cancelling)
        return;
    if (m_sessionOpen) {
        m_phase = Phase::Cancelling;
        send(base::json::Value::object({{"type", "cancel_session"}}));
    } else {
        createSession();
    }
}

void GreetdBackend::createSession()
{
    m_retry = false;
    m_sessionOpen = true;
    m_phase = Phase::Authenticating;
    send(base::json::Value::object({{"type", "create_session"}, {"username", m_userName}}));
}

void GreetdBackend::reset()
{
    m_retry = false;
    if (m_sessionOpen && (m_phase == Phase::Idle || m_waitingForResponse)) {
        m_waitingForResponse = false;
        m_phase = Phase::Cancelling;
        send(base::json::Value::object({{"type", "cancel_session"}}));
    }
}

void GreetdBackend::send(const base::json::Value &request)
{
    if (m_socket < 0) {
        connectionFailed();
        return;
    }
    std::string payload = request.serialize();
    const uint32_t length = uint32_t(payload.size());
    m_output.append(reinterpret_cast<const char *>(&length), sizeof(length));
    m_output += payload;
    explicit_bzero(payload.data(), payload.size());
    flush();
    if (m_socket >= 0)
        m_timeout.start(std::chrono::milliseconds(30000));
}

void GreetdBackend::flush()
{
    while (!m_output.empty() && m_socket >= 0) {
        const ssize_t written = ::send(m_socket, m_output.data(), m_output.size(), MSG_NOSIGNAL);
        if (written < 0 && errno == EINTR)
            continue;
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        if (written <= 0) {
            connectionFailed();
            return;
        }
        explicit_bzero(m_output.data(), size_t(written));
        m_output.erase(0, size_t(written));
    }
    if (m_socket >= 0)
        m_loop.setWatchEvents(m_watch, m_output.empty() ? EPOLLIN : EPOLLIN | EPOLLOUT);
}

void GreetdBackend::readResponses()
{
    char chunk[4096];
    while (m_socket >= 0) {
        const ssize_t received = recv(m_socket, chunk, sizeof(chunk), 0);
        if (received < 0 && errno == EINTR)
            continue;
        if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (received <= 0) {
            connectionFailed();
            return;
        }
        m_buffer.append(chunk, size_t(received));
        // Parse incrementally, before seeing EOF, and bound partial frames.
        while (m_socket >= 0 && m_buffer.size() >= sizeof(uint32_t)) {
            uint32_t length;
            memcpy(&length, m_buffer.data(), sizeof(length));
            if (length > 65536) {
                connectionFailed();
                return;
            }
            if (m_buffer.size() < sizeof(length) + size_t(length))
                break;
            const auto document = base::json::Value::parse(
                    std::string_view(m_buffer).substr(sizeof(length), length));
            m_buffer.erase(0, sizeof(length) + size_t(length));
            if (!document || !document->isObject() || m_waitingForResponse
                || m_phase == Phase::Idle || m_phase == Phase::Complete) {
                connectionFailed();
                return;
            }
            m_timeout.stop();
            handleResponse(*document);
        }
    }
}

void GreetdBackend::handleResponse(const base::json::Value &response)
{
    const std::string type = response["type"].toString();
    if (type == "error") {
        fail();
        return;
    }
    if (type == "success") {
        if (m_phase == Phase::Cancelling) {
            m_sessionOpen = false;
            m_phase = Phase::Idle;
            if (m_retry)
                createSession();
        } else if (m_phase == Phase::Authenticating) {
            m_phase = Phase::Starting;
            // The command and environment are for greetd; cutefish-dm starts
            // the session its id names and sets the environment itself.
            base::json::Value start = base::json::Value::object(
                    {{"cmd",
                      stringArray(m_session.command.empty()
                                          ? std::vector<std::string> {"cutefish-session"}
                                          : m_session.command)},
                     {"env", stringArray(m_session.environment)}});
            if (!m_session.id.empty())
                start.insert("session", m_session.id);
            start.insert("type", "start_session");
            send(start);
        } else if (m_phase == Phase::Starting) {
            m_phase = Phase::Complete;
            succeeded();
        }
        return;
    }
    if (type != "auth_message" || m_phase != Phase::Authenticating) {
        fail();
        return;
    }
    const std::string kind = response["auth_message_type"].toString();
    const std::string message = response["auth_message"].toString();
    if (kind == "secret" || kind == "visible") {
        m_waitingForResponse = true;
        prompted(AuthPrompt {message, kind == "secret"});
    } else if (kind == "info" || kind == "error") {
        notice(message, kind == "error");
        send(base::json::Value::object({{"response", base::json::Value()}, {"type", "post_auth_message_response"}}));
    } else {
        connectionFailed();
    }
}

void GreetdBackend::respond(Secret response)
{
    if (m_phase != Phase::Authenticating || !m_waitingForResponse)
        return;
    m_waitingForResponse = false;
    const char *data = response.isEmpty() ? "" : response.constData();
    base::json::Value answer(std::string_view(data, response.size()));
    response.clear();
    send(base::json::Value::object(
            {{"response", std::move(answer)}, {"type", "post_auth_message_response"}}));
}

void GreetdBackend::closeSocket()
{
    if (m_watch)
        m_loop.unwatch(std::exchange(m_watch, 0));
    if (m_socket >= 0)
        close(std::exchange(m_socket, -1));
    explicit_bzero(m_output.data(), m_output.size());
    m_output.clear();
    m_buffer.clear();
    m_waitingForResponse = false;
    m_sessionOpen = false;
}

void GreetdBackend::connectionFailed()
{
    closeSocket();
    m_timeout.stop();
    m_retry = false;
    if (m_phase == Phase::Complete)
        return;
    m_phase = Phase::Idle;
    failed(tr("Authentication service unavailable"));
}

void GreetdBackend::fail()
{
    m_timeout.stop();
    m_waitingForResponse = false;
    m_retry = false;
    if (m_phase == Phase::Complete)
        return;
    m_phase = Phase::Idle;
    failed(tr("Sign-in failed"));
}

} // namespace cutefish::auth
