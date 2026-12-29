/*
 * Minimal Debug Adapter Protocol transport.
 *
 * This file is part of the Code::Blocks DAP debugger plugin and is licensed
 * under the GNU General Public License, version 3.
 *
 * No wxWidgets or Code::Blocks dependencies, so it can be tested on its own.
 */
#ifndef DAPCLIENT_H
#define DAPCLIENT_H

#include <sys/types.h>

#include <functional>
#include <map>
#include <string>

#include "../contrib/clangd_client/src/LSPclient/json.hpp"

/** Runs a debug adapter as a child process and exchanges DAP messages with it
  * over its stdin and stdout. Nothing blocks on input: call Poll() regularly. */
class DapClient
{
    public:
        typedef nlohmann::json Json;
        /** Called with the whole response message. */
        typedef std::function<void (const Json &response)> ResponseHandler;
        /** Called for events and for requests made by the adapter. */
        typedef std::function<void (const Json &message)> MessageHandler;

        DapClient();
        ~DapClient();

        DapClient(const DapClient &) = delete;
        DapClient &operator=(const DapClient &) = delete;

        bool Start(const std::string &adapterPath, std::string &error);
        /** Kills the adapter. Pending response handlers are dropped. */
        void Stop();
        bool IsStarted() const { return m_pid > 0; }

        void Request(const std::string &command, const Json &arguments,
                     ResponseHandler handler = ResponseHandler());
        /** Answers a request made by the adapter. */
        void Respond(const Json &request, bool success, const Json &body = Json::object());

        /** Dispatches all messages which have arrived.
          * @return False once the adapter has closed the connection. */
        bool Poll(const MessageHandler &onMessage);

    private:
        void Send(const Json &message);
        bool NextMessage(Json &message);

        pid_t m_pid;
        int m_input;  ///< Write end of the adapter's stdin.
        int m_output; ///< Read end of the adapter's stdout.
        int m_seq;
        unsigned m_generation; ///< Changes on Start() and Stop().
        bool m_polling;
        std::string m_buffer;
        std::map<int, ResponseHandler> m_handlers;
};

#endif // DAPCLIENT_H
