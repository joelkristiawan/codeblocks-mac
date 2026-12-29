/*
 * Code::Blocks debugger plugin for lldb-dap (Debug Adapter Protocol).
 *
 * This file is part of the Code::Blocks DAP debugger plugin and is licensed
 * under the GNU General Public License, version 3.
 */
#include <sdk.h>

#ifndef CB_PRECOMP
    #include <wx/app.h>
    #include <wx/button.h>
    #include <wx/panel.h>
    #include <wx/sizer.h>
    #include <wx/stattext.h>
    #include <wx/textctrl.h>

    #include <cbeditor.h>
    #include <cbproject.h>
    #include <editormanager.h>
    #include <globals.h>
    #include <logmanager.h>
    #include <macrosmanager.h>
    #include <manager.h>
    #include <pluginmanager.h>
    #include <projectbuildtarget.h>
    #include <projectfile.h>
    #include <projectmanager.h>
    #include <sdk_events.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <sys/stat.h>
#include <unistd.h>

#include <wx/cmdline.h>
#include <wx/filename.h>
#include <wx/textdlg.h>

#include <cbdebugger_interfaces.h>
#include <cbstyledtextctrl.h>
#include <configmanager.h>
#include <infowindow.h>

#include "debugger_dap.h"

namespace
{
PluginRegistrant<DebuggerDAP> reg(wxT("DebuggerDAP"));

const int idTimer = wxNewId();
const int MaxChildren = 500;

typedef DapClient::Json Json;

std::string ToStd(const wxString &s)
{
    const wxScopedCharBuffer buffer = s.utf8_str();
    return std::string(buffer.data(), buffer.length());
}

wxString FromStd(const std::string &s)
{
    wxString result = wxString::FromUTF8(s.data(), s.size());
    if (result.empty() && !s.empty())
        result = wxString(s.data(), wxConvISO8859_1, s.size());
    return result;
}

/** A string member of @c object, or empty if it is missing or of another type. */
wxString Str(const Json &object, const char *key)
{
    const Json::const_iterator it = object.find(key);
    if (it == object.end() || !it->is_string())
        return wxString();
    return FromStd(it->get<std::string>());
}

int64_t Int(const Json &object, const char *key, int64_t fallback = 0)
{
    const Json::const_iterator it = object.find(key);
    if (it == object.end() || !it->is_number())
        return fallback;
    return it->get<int64_t>();
}

bool Succeeded(const Json &response)
{
    return response.value("success", false);
}

Json Body(const Json &message)
{
    const Json::const_iterator it = message.find("body");
    return it != message.end() && it->is_object() ? *it : Json::object();
}

Json Array(const Json &object, const char *key)
{
    const Json::const_iterator it = object.find(key);
    return it != object.end() && it->is_array() ? *it : Json::array();
}

wxString ErrorText(const Json &response)
{
    const Json body = Body(response);
    const Json::const_iterator error = body.find("error");
    if (error != body.end() && error->is_object())
    {
        const wxString text = Str(*error, "format");
        if (!text.empty())
            return text;
    }
    return Str(response, "message");
}

bool SameFile(const wxString &a, const wxString &b)
{
    return wxFileName(a).SameAs(wxFileName(b));
}

wxString ShellQuote(wxString s)
{
    s.Replace(wxT("'"), wxT("'\\''"));
    return wxT("'") + s + wxT("'");
}
} // anonymous namespace

// ---------------------------------------------------------------------------
// Breakpoints, watches, configuration

wxString DapBreakpoint::GetType() const
{
    return temporary ? _("Temporary") : _("Code");
}

wxString DapBreakpoint::GetInfo() const
{
    wxString info;
    if (!condition.empty())
        info << _("condition: ") << condition;
    if (!message.empty())
        info << (info.empty() ? wxT("") : wxT("; ")) << message;
    return info;
}

bool DapWatch::SetValue(const wxString &v)
{
    if (value != v)
    {
        value = v;
        MarkAsChanged(true);
    }
    return true;
}

wxString DapConfiguration::GetAdapterPath()
{
    wxString path = m_config.Read(wxT("adapter_path"), wxEmptyString);
    if (!path.empty())
        return path;

    static const wxChar *candidates[] =
    {
        wxT("/Library/Developer/CommandLineTools/usr/bin/lldb-dap"),
        wxT("/Applications/Xcode.app/Contents/Developer/usr/bin/lldb-dap")
    };
    for (const wxChar *candidate : candidates)
    {
        if (wxFileName::IsFileExecutable(candidate))
            return candidate;
    }
    return wxT("lldb-dap");
}

wxPanel* DapConfiguration::MakePanel(wxWindow *parent)
{
    wxPanel *panel = new wxPanel(parent);
    wxBoxSizer *sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(new wxStaticText(panel, wxID_ANY, _("Path to lldb-dap (leave empty to detect):")),
               0, wxALL, 8);
    wxTextCtrl *path = new wxTextCtrl(panel, wxID_ANY, m_config.Read(wxT("adapter_path"), wxEmptyString));
    path->SetName(wxT("adapter_path"));
    sizer->Add(path, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);
    panel->SetSizer(sizer);
    return panel;
}

bool DapConfiguration::SaveChanges(wxPanel *panel)
{
    wxTextCtrl *path = static_cast<wxTextCtrl*>(wxWindow::FindWindowByName(wxT("adapter_path"), panel));
    if (path)
        m_config.Write(wxT("adapter_path"), path->GetValue());
    return true;
}

// ---------------------------------------------------------------------------
// Plugin

DebuggerDAP::DebuggerDAP() :
    cbDebuggerPlugin(_("LLDB (DAP) debugger"), wxT("lldb_dap_debugger")),
    m_state(State::Idle),
    m_configured(false),
    m_breakAtMain(false),
    m_stop(0),
    m_exitCode(0),
    m_attachPid(0),
    m_project(nullptr),
    m_activeFrame(0),
    m_threadId(0),
    m_cursorLine(-1)
{
}

void DebuggerDAP::OnAttachReal()
{
    m_timer.SetOwner(this, idTimer);
    Bind(wxEVT_TIMER, &DebuggerDAP::OnTimer, this, idTimer);
}

void DebuggerDAP::OnReleaseReal(cb_unused bool appShutDown)
{
    m_timer.Stop();
    Unbind(wxEVT_TIMER, &DebuggerDAP::OnTimer, this, idTimer);
    if (m_state != State::Idle)
    {
        m_client.Request("disconnect", Json{{"terminateDebuggee", m_attachPid == 0}});
        m_client.Stop();
        m_state = State::Idle;
    }
}

void DebuggerDAP::SetupToolsMenu(cb_unused wxMenu &menu)
{
}

bool DebuggerDAP::SupportsFeature(cbDebuggerFeature::Flags flag)
{
    switch (flag)
    {
        case cbDebuggerFeature::Breakpoints:
        case cbDebuggerFeature::Callstack:
        case cbDebuggerFeature::Watches:
        case cbDebuggerFeature::ValueTooltips:
        case cbDebuggerFeature::Threads:
        case cbDebuggerFeature::RunToCursor:
            return true;
        default:
            return false;
    }
}

cbDebuggerConfiguration* DebuggerDAP::LoadConfig(const ConfigManagerWrapper &config)
{
    return new DapConfiguration(config);
}

// ---------------------------------------------------------------------------
// Session

bool DebuggerDAP::Debug(bool breakOnEntry)
{
    if (m_state != State::Idle || WaitingCompilerToFinish())
        return false;

    m_project = Manager::Get()->GetProjectManager()->GetActiveProject();
    if (!m_project)
        return false;
    m_buildTarget = m_project->GetActiveBuildTarget();

    if (!EnsureBuildUpToDate(breakOnEntry ? StartTypeStepInto : StartTypeRun))
        return false;

    // Otherwise CompilerFinished() continues. It may already have done so.
    if (!WaitingCompilerToFinish() && m_state == State::Idle)
        return StartSession(breakOnEntry);
    return true;
}

bool DebuggerDAP::CompilerFinished(bool compilerFailed, StartType startType)
{
    if (compilerFailed || startType == StartTypeUnknown)
        return false;
    return StartSession(startType == StartTypeStepInto);
}

bool DebuggerDAP::StartSession(bool breakOnEntry)
{
    if (m_state != State::Idle || !m_project)
        return false;

    if (!m_project->BuildTargetValid(m_buildTarget, false))
    {
        const int index = m_project->SelectTarget();
        if (index == -1)
            return false;
        m_buildTarget = m_project->GetBuildTarget(index)->GetTitle();
    }
    ProjectBuildTarget *target = m_project->GetBuildTarget(m_buildTarget);

    wxString program, directory;
    if (!GetDebuggee(program, directory, target))
        return false;
    if (!wxFileName::FileExists(program))
    {
        cbMessageBox(wxString::Format(_("The program to debug does not exist:\n%s"), program),
                     _("Error"), wxICON_ERROR);
        return false;
    }

    wxString parameters = target->GetExecutionParameters();
    Manager::Get()->GetMacrosManager()->ReplaceMacros(parameters, target);
    Json arguments = Json::array();
    if (!parameters.empty())
    {
        for (const wxString &argument : wxCmdLineParser::ConvertStringToArgs(parameters, wxCMD_LINE_SPLIT_UNIX))
            arguments.push_back(ToStd(argument));
    }

    const bool useTerminal = target->GetTargetType() == ttConsoleOnly && target->GetUseConsoleRunner();
    Json launch =
    {
        {"program", ToStd(program)},
        {"args", arguments},
        {"cwd", ToStd(directory)},
        {"console", useTerminal ? "integratedTerminal" : "internalConsole"}
    };

    m_attachPid = 0;
    m_breakAtMain = breakOnEntry;
    return Launch("launch", launch);
}

void DebuggerDAP::AttachToProcess(const wxString &pid)
{
    long value = 0;
    if (m_state != State::Idle || !pid.ToLong(&value) || value <= 0)
        return;

    m_project = Manager::Get()->GetProjectManager()->GetActiveProject();
    m_attachPid = value;
    m_breakAtMain = false;
    if (!Launch("attach", Json{{"pid", value}}))
        m_attachPid = 0;
}

bool DebuggerDAP::Launch(const std::string &request, const Json &arguments)
{
    const wxString adapter = static_cast<DapConfiguration&>(GetActiveConfig()).GetAdapterPath();
    std::string error;
    if (!m_client.Start(ToStd(adapter), error))
    {
        Log(wxString::Format(_("Could not start %s: %s"), adapter, FromStd(error)), Logger::error);
        cbMessageBox(wxString::Format(_("Could not start the debug adapter:\n%s\n\n%s"), adapter, FromStd(error)),
                     _("Error"), wxICON_ERROR);
        return false;
    }

    ShowLog(false);
    Log(wxString::Format(_("Starting debugger: %s"), adapter));

    m_state = State::Starting;
    m_configured = false;
    m_exitCode = 0;
    m_launchRequest = request;
    m_launchArguments = arguments;
    m_partialOutput.clear();
    for (const cb::shared_ptr<DapBreakpoint> &bp : m_breakpoints)
    {
        bp->verified = false;
        bp->adapterId = -1;
        bp->message.clear();
    }

    if (!m_locals)
    {
        m_locals = cb::shared_ptr<DapWatch>(new DapWatch(_("Locals")));
        m_locals->Expand(true);
        Manager::Get()->GetDebuggerManager()->GetWatchesDialog()->AddSpecialWatch(m_locals, true);
    }

    const Json initialize =
    {
        {"clientID", "codeblocks"},
        {"adapterID", "lldb-dap"},
        {"linesStartAt1", true},
        {"columnsStartAt1", true},
        {"pathFormat", "path"},
        {"supportsVariableType", true},
        {"supportsRunInTerminalRequest", true}
    };
    m_client.Request("initialize", initialize, [this](const Json &response)
    {
        if (!Succeeded(response))
        {
            Log(_("The debug adapter failed to initialize: ") + ErrorText(response), Logger::error);
            EndSession();
            return;
        }
        m_client.Request(m_launchRequest, m_launchArguments, [this](const Json &launched)
        {
            if (!Succeeded(launched))
            {
                const wxString message = ErrorText(launched);
                Log(_("Could not debug the program: ") + message, Logger::error);
                EndSession();
                cbMessageBox(_("Could not debug the program:\n") + message, _("Error"), wxICON_ERROR);
            }
        });
    });

    m_timer.Start(15);
    NotifyPlugins(cbEVT_DEBUGGER_STARTED);
    return true;
}

void DebuggerDAP::Stop()
{
    if (m_state == State::Idle)
        return;

    // Stopping while the adapter is not answering must not leave the session hanging.
    if (m_state == State::Starting)
    {
        EndSession();
        return;
    }
    m_client.Request("disconnect", Json{{"terminateDebuggee", m_attachPid == 0}},
                     [this](const Json&) { EndSession(); });
}

void DebuggerDAP::DetachFromProcess()
{
    if (m_state != State::Idle)
        m_client.Request("disconnect", Json{{"terminateDebuggee", false}},
                         [this](const Json&) { EndSession(); });
}

void DebuggerDAP::EndSession()
{
    if (m_state == State::Idle)
        return;

    m_timer.Stop();
    m_client.Stop();
    m_state = State::Idle;
    ++m_stop;
    m_attachPid = 0;
    m_cursorFile.clear();
    m_cursorLine = -1;
    m_frames.clear();
    m_frameIds.clear();
    m_activeFrame = 0;
    m_threads.clear();
    m_threadIds.clear();

    for (size_t ii = 0; ii < m_breakpoints.size(); )
    {
        if (m_breakpoints[ii]->temporary)
            m_breakpoints.erase(m_breakpoints.begin() + ii);
        else
            ++ii;
    }

    if (Manager::IsAppShuttingDown())
        return;

    if (m_locals)
        m_locals->RemoveChildren();
    NotifyWatchesChanged();

    DebuggerManager *manager = Manager::Get()->GetDebuggerManager();
    ClearActiveMarkFromAllEditors();
    manager->GetBacktraceDialog()->Reload();
    manager->GetThreadsDialog()->Reload();
    manager->GetBreakpointDialog()->Reload();
    manager->GetInterfaceFactory()->HideValueTooltip();

    Log(wxString::Format(_("Debugger finished with status %d"), m_exitCode));
    NotifyPlugins(cbEVT_DEBUGGER_FINISHED);
    MarkAsStopped();
}

void DebuggerDAP::OnTimer(cb_unused wxTimerEvent &event)
{
    if (!m_client.Poll([this](const Json &message) { OnAdapterMessage(message); }) && m_state != State::Idle)
    {
        Log(_("The debug adapter closed the connection."), Logger::warning);
        EndSession();
    }
}

void DebuggerDAP::OnAdapterMessage(const Json &message)
{
    const wxString type = Str(message, "type");
    if (type == wxT("request"))
    {
        if (Str(message, "command") == wxT("runInTerminal"))
            OnRunInTerminal(message);
        else
            m_client.Respond(message, false);
        return;
    }

    const wxString event = Str(message, "event");
    const Json body = Body(message);

    if (event == wxT("initialized"))
    {
        std::set<wxString> files;
        for (const cb::shared_ptr<DapBreakpoint> &bp : m_breakpoints)
            files.insert(bp->file);
        m_configured = true;
        for (const wxString &file : files)
            SendBreakpoints(file);
        if (m_breakAtMain)
            SendFunctionBreakpoints(true);
        m_client.Request("configurationDone", Json::object(), [this](const Json&)
        {
            if (m_state == State::Starting)
                m_state = State::Running;
        });
    }
    else if (event == wxT("stopped"))
        OnStopped(body);
    else if (event == wxT("continued"))
    {
        if (m_state == State::Stopped)
        {
            m_state = State::Running;
            ++m_stop;
            ClearActiveMarkFromAllEditors();
            NotifyPlugins(cbEVT_DEBUGGER_CONTINUED);
        }
    }
    else if (event == wxT("output"))
        OnOutput(body);
    else if (event == wxT("exited"))
        m_exitCode = Int(body, "exitCode");
    else if (event == wxT("terminated"))
        EndSession();
    else if (event == wxT("breakpoint"))
    {
        const Json::const_iterator it = body.find("breakpoint");
        if (it == body.end())
            return;
        const int id = Int(*it, "id", -1);
        for (const cb::shared_ptr<DapBreakpoint> &bp : m_breakpoints)
        {
            if (id >= 0 && bp->adapterId == id)
            {
                bp->verified = it->value("verified", bp->verified);
                if (bp->verified)
                    bp->message.clear();
                Manager::Get()->GetDebuggerManager()->GetBreakpointDialog()->Reload();
            }
        }
    }
}

void DebuggerDAP::OnOutput(const Json &body)
{
    const std::string category = ToStd(Str(body, "category"));
    if (category == "telemetry")
        return;

    std::string &buffer = m_partialOutput[category];
    buffer += ToStd(Str(body, "output"));
    size_t end;
    while ((end = buffer.find('\n')) != std::string::npos)
    {
        std::string line = buffer.substr(0, end);
        buffer.erase(0, end + 1);
        if (!line.empty() && line[line.size() - 1] == '\r')
            line.erase(line.size() - 1);
        Log(FromStd(line), category == "stderr" ? Logger::warning : Logger::info);
    }
}

/** Console programs run in a Terminal window, so that they can read input. */
void DebuggerDAP::OnRunInTerminal(const Json &request)
{
    const Json::const_iterator found = request.find("arguments");
    const Json arguments = found != request.end() ? *found : Json::object();

    wxString script = wxT("#!/bin/sh\nrm -f \"$0\"\n");
    const wxString directory = Str(arguments, "cwd");
    if (!directory.empty())
        script << wxT("cd ") << ShellQuote(directory) << wxT("\n");

    const Json::const_iterator env = arguments.find("env");
    if (env != arguments.end() && env->is_object())
    {
        for (Json::const_iterator it = env->begin(); it != env->end(); ++it)
        {
            if (it.value().is_string())
                script << wxT("export ") << FromStd(it.key()) << wxT("=")
                       << ShellQuote(FromStd(it.value().get<std::string>())) << wxT("\n");
        }
    }

    script << wxT("exec");
    for (const Json &argument : Array(arguments, "args"))
    {
        if (argument.is_string())
            script << wxT(" ") << ShellQuote(FromStd(argument.get<std::string>()));
    }
    script << wxT("\n");

    wxString temporary = wxFileName::GetTempDir() + wxT("/cb_debug_XXXXXX.command");
    std::string path = ToStd(temporary);
    const int fd = mkstemps(&path[0], 8); // 8 == strlen(".command")
    bool ok = fd >= 0;
    if (ok)
    {
        const std::string content = ToStd(script);
        ok = write(fd, content.data(), content.size()) == static_cast<ssize_t>(content.size())
             && fchmod(fd, 0700) == 0;
        close(fd);
    }
    if (ok)
    {
        // Open the terminal the same way as Build -> Run does.
        wxString command = Manager::Get()->GetConfigManager(wxT("app"))->Read(wxT("/console_terminal"),
                                                                             DEFAULT_CONSOLE_TERM);
        const wxString file = FromStd(path);
        command.Replace(wxT("$TITLE"), wxT("'Debug'"));
        command.Replace(wxT("$WORKDIR"), wxT("."));
        if (!command.Replace(wxT("$SCRIPT"), file))
            command << wxT(" \"") << file << wxT("\"");
        DebugLog(command);
        ok = wxExecute(command, wxEXEC_ASYNC) != 0;
    }

    if (!ok)
        Log(_("Could not open a terminal window for the program."), Logger::error);
    m_client.Respond(request, ok);
}

void DebuggerDAP::OnStopped(const Json &body)
{
    m_state = State::Stopped;
    ++m_stop;
    m_threadId = Int(body, "threadId", m_threadId);

    // Temporary breakpoints (run to cursor, step into main) last until the first stop.
    std::set<wxString> files;
    for (size_t ii = 0; ii < m_breakpoints.size(); )
    {
        if (m_breakpoints[ii]->temporary)
        {
            files.insert(m_breakpoints[ii]->file);
            m_breakpoints.erase(m_breakpoints.begin() + ii);
        }
        else
            ++ii;
    }
    for (const wxString &file : files)
        SendBreakpoints(file);
    if (m_breakAtMain)
    {
        m_breakAtMain = false;
        SendFunctionBreakpoints(false);
    }
    if (!files.empty())
        Manager::Get()->GetDebuggerManager()->GetBreakpointDialog()->Reload();

    const wxString description = Str(body, "description");
    if (Str(body, "reason") == wxT("exception") && !description.empty())
    {
        Log(_("Program stopped: ") + description, Logger::warning);
        InfoWindow::Display(_("Program stopped"), description, 5000);
    }

    RequestThreads();
    RequestStack(true);
    NotifyPlugins(cbEVT_DEBUGGER_PAUSED);
}

void DebuggerDAP::Resume(const std::string &command, bool byInstruction)
{
    if (m_state != State::Stopped)
        return;

    Json arguments = {{"threadId", m_threadId}};
    if (byInstruction)
        arguments["granularity"] = "instruction";

    m_state = State::Running;
    ++m_stop;
    ClearActiveMarkFromAllEditors();
    m_client.Request(command, arguments, [this](const Json &response)
    {
        if (!Succeeded(response))
        {
            Log(ErrorText(response), Logger::error);
            m_state = State::Stopped;
        }
    });
    NotifyPlugins(cbEVT_DEBUGGER_CONTINUED);
}

void DebuggerDAP::Continue()            { Resume("continue"); }
void DebuggerDAP::Next()                { Resume("next"); }
void DebuggerDAP::NextInstruction()     { Resume("next", true); }
void DebuggerDAP::Step()                { Resume("stepIn"); }
void DebuggerDAP::StepIntoInstruction() { Resume("stepIn", true); }
void DebuggerDAP::StepOut()             { Resume("stepOut"); }

void DebuggerDAP::Break()
{
    if (m_state == State::Running)
        m_client.Request("pause", Json{{"threadId", m_threadId}});
}

// ---------------------------------------------------------------------------
// Threads and call stack

void DebuggerDAP::RequestThreads()
{
    m_client.Request("threads", Json(), [this](const Json &response)
    {
        if (!Succeeded(response))
            return;
        m_threads.clear();
        m_threadIds.clear();
        int number = 1;
        for (const Json &thread : Array(Body(response), "threads"))
        {
            const int64_t id = Int(thread, "id");
            m_threadIds.push_back(id);
            m_threads.push_back(cb::shared_ptr<cbThread>(new cbThread(id == m_threadId, number++,
                                                                      Str(thread, "name"))));
        }
        Manager::Get()->GetDebuggerManager()->GetThreadsDialog()->Reload();
    });
}

bool DebuggerDAP::SwitchToThread(int thread_number)
{
    if (m_state != State::Stopped || thread_number < 1 || thread_number > static_cast<int>(m_threadIds.size()))
        return false;

    m_threadId = m_threadIds[thread_number - 1];
    ++m_stop;
    RequestThreads();
    RequestStack(true);
    return true;
}

void DebuggerDAP::RequestStack(bool moveCursor)
{
    if (m_state != State::Stopped)
        return;

    const unsigned stop = m_stop;
    const Json arguments = {{"threadId", m_threadId}, {"startFrame", 0}, {"levels", 200}};
    m_client.Request("stackTrace", arguments, [this, stop, moveCursor](const Json &response)
    {
        if (stop != m_stop || !Succeeded(response))
            return;

        m_frames.clear();
        m_frameIds.clear();
        int firstWithSource = -1;
        for (const Json &entry : Array(Body(response), "stackFrames"))
        {
            cb::shared_ptr<cbStackFrame> frame(new cbStackFrame);
            const int number = m_frames.size();
            frame->SetNumber(number);
            frame->SetSymbol(Str(entry, "name"));
            unsigned long long address = 0;
            Str(entry, "instructionPointerReference").ToULongLong(&address, 16);
            frame->SetAddress(address);

            const Json::const_iterator source = entry.find("source");
            if (source != entry.end() && source->is_object())
            {
                const wxString path = Str(*source, "path");
                if (!path.empty() && wxFileName::FileExists(path))
                {
                    frame->SetFile(path, wxString::Format(wxT("%d"), static_cast<int>(Int(entry, "line"))));
                    if (firstWithSource < 0)
                        firstWithSource = number;
                }
            }
            frame->MakeValid(true);
            m_frames.push_back(frame);
            m_frameIds.push_back(Int(entry, "id"));
        }

        if (moveCursor)
        {
            // E.g. after a pause or a crash the innermost frames are often in a system library.
            const bool autoSwitch = cbDebuggerCommonConfig::GetFlag(cbDebuggerCommonConfig::AutoSwitchFrame);
            ShowFrame(autoSwitch && firstWithSource > 0 ? firstWithSource : 0);
            BringCBToFront();
        }
        else
            Manager::Get()->GetDebuggerManager()->GetBacktraceDialog()->Reload();
    });
}

/** Moves the editor to a frame and reads the variables there. */
void DebuggerDAP::ShowFrame(int index)
{
    if (index < 0 || index >= static_cast<int>(m_frames.size()))
        return;
    m_activeFrame = index;

    const cbStackFrame &frame = *m_frames[index];
    long line = -1;
    m_cursorFile = frame.GetFilename();
    if (m_cursorFile.empty() || !frame.GetLine().ToLong(&line))
        line = -1;
    m_cursorLine = line;

    ClearActiveMarkFromAllEditors();
    if (line > 0)
    {
        SyncEditor(m_cursorFile, line);
        Log(wxString::Format(_("At %s:%ld"), m_cursorFile, line));
    }
    else
        Log(wxString::Format(_("In %s (no source)"), frame.GetSymbol()));

    Manager::Get()->GetDebuggerManager()->GetBacktraceDialog()->Reload();
    RefreshWatches();

    CodeBlocksEvent event(cbEVT_DEBUGGER_CURSOR_CHANGED);
    event.SetPlugin(this);
    Manager::Get()->ProcessEvent(event);
}

void DebuggerDAP::SwitchToFrame(int number)
{
    if (m_state != State::Stopped)
        return;
    ++m_stop;
    ShowFrame(number);
}

int DebuggerDAP::GetStackFrameCount() const
{
    return m_frames.size();
}

cb::shared_ptr<const cbStackFrame> DebuggerDAP::GetStackFrame(int index) const
{
    return m_frames.at(index);
}

int DebuggerDAP::CurrentFrameId() const
{
    if (m_activeFrame < 0 || m_activeFrame >= static_cast<int>(m_frameIds.size()))
        return -1;
    return m_frameIds[m_activeFrame];
}

void DebuggerDAP::GetCurrentPosition(wxString &filename, int &line)
{
    filename = m_cursorFile;
    line = m_cursorLine;
}

void DebuggerDAP::RequestUpdate(DebugWindows window)
{
    if (m_state != State::Stopped)
        return;

    switch (window)
    {
        case Backtrace:
            RequestStack(false);
            break;
        case Threads:
            RequestThreads();
            break;
        case Watches:
            RefreshWatches();
            break;
        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// Breakpoints

/** The protocol replaces all breakpoints of a file at once. */
void DebuggerDAP::SendBreakpoints(const wxString &file)
{
    if (m_state == State::Idle || !m_configured)
        return;

    Json list = Json::array();
    std::vector<cb::shared_ptr<DapBreakpoint> > sent;
    for (const cb::shared_ptr<DapBreakpoint> &bp : m_breakpoints)
    {
        if (bp->file != file || !bp->enabled)
            continue;
        Json item = {{"line", bp->line}};
        if (!bp->condition.empty())
            item["condition"] = ToStd(bp->condition);
        list.push_back(item);
        sent.push_back(bp);
    }

    const Json arguments =
    {
        {"source", {{"path", ToStd(file)}, {"name", ToStd(wxFileName(file).GetFullName())}}},
        {"breakpoints", list}
    };
    m_client.Request("setBreakpoints", arguments, [this, sent](const Json &response)
    {
        if (!Succeeded(response))
        {
            Log(_("Could not set breakpoints: ") + ErrorText(response), Logger::error);
            return;
        }
        const Json results = Array(Body(response), "breakpoints");
        for (size_t ii = 0; ii < sent.size() && ii < results.size(); ++ii)
        {
            sent[ii]->adapterId = Int(results[ii], "id", -1);
            sent[ii]->verified = results[ii].value("verified", false);
            sent[ii]->message = sent[ii]->verified ? wxString() : Str(results[ii], "message");
        }
    });
}

void DebuggerDAP::SendFunctionBreakpoints(bool breakAtMain)
{
    Json list = Json::array();
    if (breakAtMain)
        list.push_back(Json{{"name", "main"}});
    m_client.Request("setFunctionBreakpoints", Json{{"breakpoints", list}});
}

cb::shared_ptr<cbBreakpoint> DebuggerDAP::AddBreakpoint(const wxString &filename, int line)
{
    cb::shared_ptr<DapBreakpoint> bp(new DapBreakpoint(filename, line, false));
    m_breakpoints.push_back(bp);
    SendBreakpoints(filename);
    return bp;
}

void DebuggerDAP::UpdateBreakpoint(cb::shared_ptr<cbBreakpoint> breakpoint)
{
    const auto it = std::find(m_breakpoints.begin(), m_breakpoints.end(), breakpoint);
    if (it == m_breakpoints.end())
        return;
    const cb::shared_ptr<DapBreakpoint> bp = *it;

    wxTextEntryDialog dialog(Manager::Get()->GetAppWindow(),
                             _("Stop only when this expression is true (empty: always):"),
                             _("Breakpoint condition"), bp->condition);
    PlaceWindow(&dialog);
    if (dialog.ShowModal() == wxID_OK)
    {
        bp->condition = dialog.GetValue();
        SendBreakpoints(bp->file);
    }
}

void DebuggerDAP::DeleteBreakpoint(cb::shared_ptr<cbBreakpoint> breakpoint)
{
    const auto it = std::find(m_breakpoints.begin(), m_breakpoints.end(), breakpoint);
    if (it == m_breakpoints.end())
        return;
    const wxString file = (*it)->file;
    m_breakpoints.erase(it);
    SendBreakpoints(file);
}

void DebuggerDAP::DeleteAllBreakpoints()
{
    std::set<wxString> files;
    for (const cb::shared_ptr<DapBreakpoint> &bp : m_breakpoints)
        files.insert(bp->file);
    m_breakpoints.clear();
    for (const wxString &file : files)
        SendBreakpoints(file);
}

void DebuggerDAP::ShiftBreakpoint(int index, int lines_to_shift)
{
    if (index < 0 || index >= static_cast<int>(m_breakpoints.size()))
        return;
    m_breakpoints[index]->line += lines_to_shift;
    SendBreakpoints(m_breakpoints[index]->file);
}

void DebuggerDAP::EnableBreakpoint(cb::shared_ptr<cbBreakpoint> breakpoint, bool enable)
{
    const auto it = std::find(m_breakpoints.begin(), m_breakpoints.end(), breakpoint);
    if (it == m_breakpoints.end())
        return;
    (*it)->enabled = enable;
    SendBreakpoints((*it)->file);
}

bool DebuggerDAP::RunToCursor(const wxString &filename, int line, cb_unused const wxString &line_text)
{
    for (const cb::shared_ptr<DapBreakpoint> &bp : m_breakpoints)
    {
        // A breakpoint is already there, so only run.
        if (bp->enabled && bp->line == line && SameFile(bp->file, filename))
        {
            if (m_state == State::Idle)
                return Debug(false);
            Continue();
            return true;
        }
    }

    m_breakpoints.push_back(cb::shared_ptr<DapBreakpoint>(new DapBreakpoint(filename, line, true)));
    Manager::Get()->GetDebuggerManager()->GetBreakpointDialog()->Reload();
    if (m_state == State::Idle)
        return Debug(false);

    SendBreakpoints(filename);
    Continue();
    return true;
}

void DebuggerDAP::CleanupWhenProjectClosed(cbProject *project)
{
    for (size_t ii = 0; ii < m_breakpoints.size(); )
    {
        if (project->GetFileByFilename(m_breakpoints[ii]->file, false, false))
            m_breakpoints.erase(m_breakpoints.begin() + ii);
        else
            ++ii;
    }
    Manager::Get()->GetDebuggerManager()->GetBreakpointDialog()->Reload();
}

// ---------------------------------------------------------------------------
// Watches

void DebuggerDAP::NotifyWatchesChanged()
{
    CodeBlocksEvent event(cbEVT_DEBUGGER_UPDATED);
    event.SetInt(int(DebugWindows::Watches));
    event.SetPlugin(this);
    Manager::Get()->ProcessEvent(event);
}

void DebuggerDAP::RefreshWatches()
{
    if (m_state != State::Stopped || CurrentFrameId() < 0)
        return;
    ReadLocals();
    for (const cb::shared_ptr<DapWatch> &watch : m_watches)
        Evaluate(watch);
}

/** A watch with children gets a placeholder, so that it can be expanded. The
  * children are read right away if it is expanded already. */
void DebuggerDAP::SetChildrenReference(const cb::shared_ptr<DapWatch> &watch, int reference)
{
    watch->reference = reference;
    if (reference > 0 && watch->IsExpanded())
    {
        ReadChildren(watch);
        return;
    }

    watch->RemoveChildren();
    if (reference > 0)
    {
        cb::shared_ptr<DapWatch> placeholder(new DapWatch(wxT("...")));
        placeholder->isPlaceholder = true;
        cbWatch::AddChild(watch, placeholder);
    }
}

void DebuggerDAP::Evaluate(cb::shared_ptr<DapWatch> watch, const std::function<void ()> &done)
{
    if (m_state != State::Stopped || CurrentFrameId() < 0)
        return;

    const unsigned stop = m_stop;
    const Json arguments =
    {
        {"expression", ToStd(watch->symbol)},
        {"frameId", CurrentFrameId()},
        {"context", "watch"}
    };
    m_client.Request("evaluate", arguments, [this, stop, watch, done](const Json &response)
    {
        if (stop != m_stop)
            return;

        const Json body = Body(response);
        const bool ok = Succeeded(response);
        watch->MarkAsChanged(false);
        watch->isError = !ok;
        watch->SetValue(ok ? Str(body, "result") : ErrorText(response));
        watch->type = ok ? Str(body, "type") : wxString();
        watch->evaluateName = watch->symbol;
        SetChildrenReference(watch, ok ? Int(body, "variablesReference") : 0);
        NotifyWatchesChanged();
        if (done)
            done();
    });
}

void DebuggerDAP::ReadLocals()
{
    if (!m_locals)
        return;

    const unsigned stop = m_stop;
    m_client.Request("scopes", Json{{"frameId", CurrentFrameId()}}, [this, stop](const Json &response)
    {
        if (stop != m_stop || !Succeeded(response))
            return;
        for (const Json &scope : Array(Body(response), "scopes"))
        {
            if (Str(scope, "name") == wxT("Locals"))
            {
                m_locals->reference = Int(scope, "variablesReference");
                ReadChildren(m_locals);
                return;
            }
        }
    });
}

/** Reads the children of a watch, keeping the existing ones where possible so
  * that they stay expanded and changes can be marked. */
void DebuggerDAP::ReadChildren(cb::shared_ptr<DapWatch> watch)
{
    const unsigned stop = m_stop;
    m_client.Request("variables", Json{{"variablesReference", watch->reference}},
                     [this, stop, watch](const Json &response)
    {
        if (stop != m_stop || !Succeeded(response))
            return;

        const Json variables = Array(Body(response), "variables");
        const int count = std::min<int>(variables.size(), MaxChildren);

        bool same = watch->GetChildCount() == count;
        for (int ii = 0; same && ii < count; ++ii)
        {
            const cb::shared_ptr<DapWatch> child = cb::static_pointer_cast<DapWatch>(watch->GetChild(ii));
            same = !child->isPlaceholder && child->symbol == Str(variables[ii], "name");
        }
        if (!same)
        {
            watch->RemoveChildren();
            for (int ii = 0; ii < count; ++ii)
                cbWatch::AddChild(watch, cb::shared_ptr<DapWatch>(new DapWatch(Str(variables[ii], "name"))));
        }

        for (int ii = 0; ii < count; ++ii)
        {
            const Json &variable = variables[ii];
            const cb::shared_ptr<DapWatch> child = cb::static_pointer_cast<DapWatch>(watch->GetChild(ii));
            child->MarkAsChanged(false);
            const wxString value = Str(variable, "value");
            if (same)
                child->SetValue(value);
            else
                child->value = value;
            child->type = Str(variable, "type");
            child->evaluateName = Str(variable, "evaluateName");
            child->parentReference = watch->reference;
            SetChildrenReference(child, Int(variable, "variablesReference"));
        }
        NotifyWatchesChanged();
        Manager::Get()->GetDebuggerManager()->GetInterfaceFactory()->UpdateValueTooltip();
    });
}

cb::shared_ptr<cbWatch> DebuggerDAP::AddWatch(const wxString &symbol, bool update)
{
    cb::shared_ptr<DapWatch> watch(new DapWatch(symbol));
    m_watches.push_back(watch);
    if (update)
        Evaluate(watch);
    return watch;
}

void DebuggerDAP::DeleteWatch(cb::shared_ptr<cbWatch> watch)
{
    const auto it = std::find(m_watches.begin(), m_watches.end(), watch);
    if (it != m_watches.end())
        m_watches.erase(it);
}

bool DebuggerDAP::HasWatch(cb::shared_ptr<cbWatch> watch)
{
    const cb::shared_ptr<cbWatch> root = cbGetRootWatch(watch);
    return root == m_locals || std::find(m_watches.begin(), m_watches.end(), root) != m_watches.end();
}

void DebuggerDAP::ExpandWatch(cb::shared_ptr<cbWatch> watch)
{
    if (m_state != State::Stopped)
        return;
    const cb::shared_ptr<DapWatch> real = cb::static_pointer_cast<DapWatch>(watch);
    if (real->reference > 0 && real->GetChildCount() == 1
        && cb::static_pointer_cast<DapWatch>(real->GetChild(0))->isPlaceholder)
    {
        ReadChildren(real);
    }
}

void DebuggerDAP::UpdateWatch(cb::shared_ptr<cbWatch> watch)
{
    if (watch == m_locals)
    {
        if (m_state == State::Stopped && CurrentFrameId() >= 0)
            ReadLocals();
    }
    else if (std::find(m_watches.begin(), m_watches.end(), watch) != m_watches.end())
        Evaluate(cb::static_pointer_cast<DapWatch>(watch));
}

bool DebuggerDAP::SetWatchValue(cb::shared_ptr<cbWatch> watch, const wxString &value)
{
    if (m_state != State::Stopped || !HasWatch(watch))
        return false;

    const cb::shared_ptr<DapWatch> real = cb::static_pointer_cast<DapWatch>(watch);
    std::string command;
    Json arguments;
    if (real->parentReference > 0)
    {
        command = "setVariable";
        arguments = {{"variablesReference", real->parentReference},
                     {"name", ToStd(real->symbol)}, {"value", ToStd(value)}};
    }
    else
    {
        command = "evaluate";
        arguments = {{"expression", ToStd(real->symbol + wxT(" = ") + value)},
                     {"frameId", CurrentFrameId()}, {"context", "watch"}};
    }

    m_client.Request(command, arguments, [this](const Json &response)
    {
        if (!Succeeded(response))
        {
            const wxString message = ErrorText(response);
            Log(_("Could not change the value: ") + message, Logger::error);
            InfoWindow::Display(_("Could not change the value"), message, 5000);
        }
        // Read everything again, the change may show up in several places.
        RefreshWatches();
    });
    return true;
}

bool DebuggerDAP::ShowValueTooltip(int style)
{
    if (m_state != State::Stopped)
        return false;
    return style == wxSCI_C_DEFAULT || style == wxSCI_C_OPERATOR || style == wxSCI_C_IDENTIFIER
           || style == wxSCI_C_WORD2 || style == wxSCI_C_GLOBALCLASS;
}

void DebuggerDAP::OnValueTooltip(const wxString &token, const wxRect &evalRect)
{
    if (m_state != State::Stopped || CurrentFrameId() < 0)
        return;

    cb::shared_ptr<DapWatch> watch(new DapWatch(token));
    m_watches.push_back(watch); // The tooltip removes it with DeleteWatch().

    const unsigned stop = m_stop;
    const Json arguments = {{"expression", ToStd(token)}, {"frameId", CurrentFrameId()}, {"context", "hover"}};
    m_client.Request("evaluate", arguments, [this, stop, watch, evalRect](const Json &response)
    {
        cbDebugInterfaceFactory *factory = Manager::Get()->GetDebuggerManager()->GetInterfaceFactory();
        if (stop != m_stop || !Succeeded(response) || factory->IsValueTooltipShown())
        {
            DeleteWatch(watch);
            return;
        }
        const Json body = Body(response);
        watch->value = Str(body, "result");
        watch->type = Str(body, "type");
        watch->evaluateName = watch->symbol;
        SetChildrenReference(watch, Int(body, "variablesReference"));
        if (!factory->ShowValueTooltip(watch, evalRect))
            DeleteWatch(watch);
    });
}

// ---------------------------------------------------------------------------
// Commands typed in the debugger log

void DebuggerDAP::SendCommand(const wxString &cmd, cb_unused bool debugLog)
{
    if (m_state != State::Stopped)
    {
        Log(_("The program must be stopped to run a debugger command."), Logger::warning);
        return;
    }

    // In the "repl" context a leading backtick runs an LLDB command.
    Json arguments = {{"expression", ToStd(wxT("`") + cmd)}, {"context", "repl"}};
    if (CurrentFrameId() >= 0)
        arguments["frameId"] = CurrentFrameId();

    Log(wxT("> ") + cmd);
    m_client.Request("evaluate", arguments, [this](const Json &response)
    {
        if (Succeeded(response))
            Log(Str(Body(response), "result"));
        else
            Log(ErrorText(response), Logger::error);
    });
}

void DebuggerDAP::NotifyPlugins(wxEventType type)
{
    CodeBlocksEvent event(type);
    event.SetPlugin(this);
    Manager::Get()->GetPluginManager()->NotifyPlugins(event);
}
