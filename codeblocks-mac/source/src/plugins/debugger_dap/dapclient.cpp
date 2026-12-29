/*
 * This file is part of the Code::Blocks DAP debugger plugin and is licensed
 * under the GNU General Public License, version 3.
 */
#include "dapclient.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

DapClient::DapClient() :
    m_pid(-1),
    m_input(-1),
    m_output(-1),
    m_seq(0),
    m_generation(0),
    m_polling(false)
{
}

DapClient::~DapClient()
{
    Stop();
}

bool DapClient::Start(const std::string &adapterPath, std::string &error)
{
    Stop();

    int toChild[2], fromChild[2];
    if (pipe(toChild) != 0)
    {
        error = strerror(errno);
        return false;
    }
    if (pipe(fromChild) != 0)
    {
        error = strerror(errno);
        close(toChild[0]);
        close(toChild[1]);
        return false;
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, toChild[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fromChild[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    // Don't let the adapter (and the debuggee) inherit the IDE's descriptors.
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif

    char *argv[] = { const_cast<char*>(adapterPath.c_str()), nullptr };
    pid_t pid = -1;
    const int result = posix_spawnp(&pid, adapterPath.c_str(), &actions, &attributes, argv, environ);

    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    close(toChild[0]);
    close(fromChild[1]);

    if (result != 0)
    {
        error = strerror(result);
        close(toChild[1]);
        close(fromChild[0]);
        return false;
    }

    m_pid = pid;
    m_input = toChild[1];
    m_output = fromChild[0];
    fcntl(m_output, F_SETFL, fcntl(m_output, F_GETFL) | O_NONBLOCK);
    fcntl(m_input, F_SETFD, FD_CLOEXEC);
    fcntl(m_output, F_SETFD, FD_CLOEXEC);
#ifdef F_SETNOSIGPIPE
    fcntl(m_input, F_SETNOSIGPIPE, 1);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    return true;
}

void DapClient::Stop()
{
    ++m_generation;
    m_handlers.clear();
    m_buffer.clear();

    if (m_input >= 0)
        close(m_input);
    if (m_output >= 0)
        close(m_output);
    m_input = m_output = -1;

    if (m_pid > 0)
    {
        // Give the adapter a moment to exit on end of input, then insist.
        for (int ii = 0; ii < 50; ++ii)
        {
            if (waitpid(m_pid, nullptr, WNOHANG) != 0)
            {
                m_pid = -1;
                return;
            }
            if (ii == 20)
                kill(m_pid, SIGTERM);
            usleep(10000);
        }
        kill(m_pid, SIGKILL);
        waitpid(m_pid, nullptr, 0);
        m_pid = -1;
    }
}

void DapClient::Request(const std::string &command, const Json &arguments, ResponseHandler handler)
{
    if (m_input < 0)
        return;

    Json message;
    message["seq"] = ++m_seq;
    message["type"] = "request";
    message["command"] = command;
    if (!arguments.is_null())
        message["arguments"] = arguments;
    if (handler)
        m_handlers[m_seq] = handler;
    Send(message);
}

void DapClient::Respond(const Json &request, bool success, const Json &body)
{
    if (m_input < 0)
        return;

    Json message;
    message["seq"] = ++m_seq;
    message["type"] = "response";
    message["request_seq"] = request.value("seq", 0);
    message["command"] = request.value("command", std::string());
    message["success"] = success;
    message["body"] = body;
    Send(message);
}

void DapClient::Send(const Json &message)
{
    // Invalid UTF-8 (e.g. from a file name) must not throw here.
    const std::string body = message.dump(-1, ' ', false, Json::error_handler_t::replace);
    const std::string data = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;

    size_t written = 0;
    while (written < data.size())
    {
        const ssize_t count = write(m_input, data.data() + written, data.size() - written);
        if (count < 0)
        {
            if (errno == EINTR)
                continue;
            return; // The adapter is gone, Poll() will report it.
        }
        written += count;
    }
}

bool DapClient::NextMessage(Json &message)
{
    for (;;)
    {
        const size_t headerEnd = m_buffer.find("\r\n\r\n");
        if (headerEnd == std::string::npos)
            return false;

        const size_t field = m_buffer.find("Content-Length:");
        if (field == std::string::npos || field > headerEnd)
        {
            m_buffer.erase(0, headerEnd + 4);
            continue;
        }

        const size_t length = strtoul(m_buffer.c_str() + field + strlen("Content-Length:"), nullptr, 10);
        if (m_buffer.size() < headerEnd + 4 + length)
            return false;

        message = Json::parse(m_buffer.substr(headerEnd + 4, length), nullptr, false);
        m_buffer.erase(0, headerEnd + 4 + length);
        if (message.is_object())
            return true;
    }
}

bool DapClient::Poll(const MessageHandler &onMessage)
{
    if (m_output < 0)
        return false;
    // A handler may open a modal dialog, which keeps the caller's timer running.
    if (m_polling)
        return true;
    m_polling = true;

    bool open = true;
    char chunk[16384];
    for (;;)
    {
        const ssize_t count = read(m_output, chunk, sizeof(chunk));
        if (count > 0)
            m_buffer.append(chunk, count);
        else if (count < 0 && errno == EINTR)
            continue;
        else
        {
            open = count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
            break;
        }
    }

    const unsigned generation = m_generation;
    Json message;
    // A handler may stop or restart the client.
    while (generation == m_generation && NextMessage(message))
    {
        if (message.value("type", std::string()) == "response")
        {
            std::map<int, ResponseHandler>::iterator it = m_handlers.find(message.value("request_seq", 0));
            if (it != m_handlers.end())
            {
                const ResponseHandler handler = it->second;
                m_handlers.erase(it);
                handler(message);
            }
        }
        else
            onMessage(message);
    }

    m_polling = false;
    return generation != m_generation || open;
}
