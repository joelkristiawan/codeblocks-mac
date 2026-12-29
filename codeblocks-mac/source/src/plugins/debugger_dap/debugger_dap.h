/*
 * Code::Blocks debugger plugin for lldb-dap (Debug Adapter Protocol).
 *
 * This file is part of the Code::Blocks DAP debugger plugin and is licensed
 * under the GNU General Public License, version 3.
 */
#ifndef DEBUGGER_DAP_H
#define DEBUGGER_DAP_H

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include <wx/timer.h>

#include <cbplugin.h>
#include <debuggermanager.h>

#include "dapclient.h"

class ProjectBuildTarget;

class DapBreakpoint : public cbBreakpoint
{
    public:
        DapBreakpoint(const wxString &filename, int line, bool temporary) :
            file(filename), line(line), enabled(true), temporary(temporary), verified(false), adapterId(-1) {}

        void SetEnabled(bool flag) override { enabled = flag; }
        wxString GetLocation() const override { return file; }
        int GetLine() const override { return line; }
        wxString GetLineString() const override { return wxString::Format(wxT("%d"), line); }
        wxString GetType() const override;
        wxString GetInfo() const override;
        bool IsEnabled() const override { return enabled; }
        bool IsVisibleInEditor() const override { return true; }
        bool IsTemporary() const override { return temporary; }

        wxString file;
        int line; ///< 1-based
        wxString condition;
        bool enabled;
        bool temporary;
        bool verified;   ///< Set by the adapter while debugging.
        int adapterId;   ///< Id given by the adapter, -1 if unknown.
        wxString message; ///< Why the adapter could not set it.
};

class DapWatch : public cbWatch
{
    public:
        explicit DapWatch(const wxString &symbol) :
            symbol(symbol), reference(0), parentReference(0), isError(false), isPlaceholder(false) {}

        void GetSymbol(wxString &s) const override { s = symbol; }
        void SetSymbol(const wxString &s) override { symbol = s; }
        uint64_t GetAddress() const override { return 0; }
        void SetAddress(uint64_t) override {}
        void GetValue(wxString &v) const override { v = value; }
        bool SetValue(const wxString &v) override;
        bool GetIsValueErrorMessage() override { return isError; }
        void SetIsValueErrorMessage(bool flag) override { isError = flag; }
        void GetFullWatchString(wxString &full) const override { full = evaluateName.empty() ? symbol : evaluateName; }
        void GetType(wxString &t) const override { t = type; }
        void SetType(const wxString &t) override { type = t; }
        wxString GetDebugString() const override { return symbol + wxT("=") + value; }

        wxString symbol, value, type, evaluateName;
        int reference;       ///< The adapter's handle for the children, 0 if there are none.
        int parentReference; ///< Handle of the container this value was read from.
        bool isError;
        bool isPlaceholder;  ///< Stands in for children which have not been read yet.
};

class DapConfiguration : public cbDebuggerConfiguration
{
    public:
        explicit DapConfiguration(const ConfigManagerWrapper &config) : cbDebuggerConfiguration(config) {}

        cbDebuggerConfiguration* Clone() const override { return new DapConfiguration(*this); }
        wxPanel* MakePanel(wxWindow *parent) override;
        bool SaveChanges(wxPanel *panel) override;

        wxString GetAdapterPath();
};

class DebuggerDAP : public cbDebuggerPlugin
{
    public:
        DebuggerDAP();

        void OnAttachReal() override;
        void OnReleaseReal(bool appShutDown) override;
        void SetupToolsMenu(wxMenu &menu) override;
        bool SupportsFeature(cbDebuggerFeature::Flags flag) override;
        cbDebuggerConfiguration* LoadConfig(const ConfigManagerWrapper &config) override;
        cbConfigurationPanel* GetConfigurationPanel(wxWindow*) override { return nullptr; }
        cbConfigurationPanel* GetProjectConfigurationPanel(wxWindow*, cbProject*) override { return nullptr; }

        bool Debug(bool breakOnEntry) override;
        void Continue() override;
        bool RunToCursor(const wxString &filename, int line, const wxString &line_text) override;
        void SetNextStatement(const wxString&, int) override {}
        void Next() override;
        void NextInstruction() override;
        void StepIntoInstruction() override;
        void Step() override;
        void StepOut() override;
        void Break() override;
        void Stop() override;
        bool IsRunning() const override { return m_state != State::Idle; }
        bool IsStopped() const override { return m_state == State::Idle || m_state == State::Stopped; }
        bool IsBusy() const override { return m_state == State::Starting; }
        int GetExitCode() const override { return m_exitCode; }

        int GetStackFrameCount() const override;
        cb::shared_ptr<const cbStackFrame> GetStackFrame(int index) const override;
        void SwitchToFrame(int number) override;
        int GetActiveStackFrame() const override { return m_activeFrame; }

        cb::shared_ptr<cbBreakpoint> AddBreakpoint(const wxString &filename, int line) override;
        cb::shared_ptr<cbBreakpoint> AddDataBreakpoint(const wxString&) override { return cb::shared_ptr<cbBreakpoint>(); }
        int GetBreakpointsCount() const override { return m_breakpoints.size(); }
        cb::shared_ptr<cbBreakpoint> GetBreakpoint(int index) override { return m_breakpoints.at(index); }
        cb::shared_ptr<const cbBreakpoint> GetBreakpoint(int index) const override { return m_breakpoints.at(index); }
        void UpdateBreakpoint(cb::shared_ptr<cbBreakpoint> breakpoint) override;
        void DeleteBreakpoint(cb::shared_ptr<cbBreakpoint> breakpoint) override;
        void DeleteAllBreakpoints() override;
        void ShiftBreakpoint(int index, int lines_to_shift) override;
        void EnableBreakpoint(cb::shared_ptr<cbBreakpoint> breakpoint, bool enable) override;

        int GetThreadsCount() const override { return m_threads.size(); }
        cb::shared_ptr<const cbThread> GetThread(int index) const override { return m_threads.at(index); }
        bool SwitchToThread(int thread_number) override;

        cb::shared_ptr<cbWatch> AddWatch(const wxString &symbol, bool update) override;
        cb::shared_ptr<cbWatch> AddMemoryRange(uint64_t, uint64_t, const wxString&, bool) override { return cb::shared_ptr<cbWatch>(); }
        void DeleteWatch(cb::shared_ptr<cbWatch> watch) override;
        bool HasWatch(cb::shared_ptr<cbWatch> watch) override;
        void ShowWatchProperties(cb::shared_ptr<cbWatch>) override {}
        bool SetWatchValue(cb::shared_ptr<cbWatch> watch, const wxString &value) override;
        void ExpandWatch(cb::shared_ptr<cbWatch> watch) override;
        void CollapseWatch(cb::shared_ptr<cbWatch>) override {}
        void UpdateWatch(cb::shared_ptr<cbWatch> watch) override;

        void SendCommand(const wxString &cmd, bool debugLog) override;

        void AttachToProcess(const wxString &pid) override;
        void DetachFromProcess() override;
        bool IsAttachedToProcess() const override { return m_attachPid != 0; }

        void GetCurrentPosition(wxString &filename, int &line) override;
        void RequestUpdate(DebugWindows window) override;

        bool ShowValueTooltip(int style) override;
        void OnValueTooltip(const wxString &token, const wxRect &evalRect) override;

    protected:
        void ConvertDirectory(wxString&, wxString, bool) override {}
        cbProject* GetProject() override { return m_project; }
        void ResetProject() override { m_project = nullptr; }
        void CleanupWhenProjectClosed(cbProject *project) override;
        bool CompilerFinished(bool compilerFailed, StartType startType) override;

    private:
        typedef DapClient::Json Json;
        enum class State { Idle, Starting, Running, Stopped };

        bool StartSession(bool breakOnEntry);
        bool Launch(const std::string &request, const Json &arguments);
        void EndSession();
        void OnTimer(wxTimerEvent &event);
        void OnAdapterMessage(const Json &message);
        void OnStopped(const Json &body);
        void OnRunInTerminal(const Json &request);
        void OnOutput(const Json &body);

        void SendBreakpoints(const wxString &file);
        void SendFunctionBreakpoints(bool breakAtMain);
        void Resume(const std::string &command, bool byInstruction = false);
        void RequestThreads();
        void RequestStack(bool moveCursor);
        void ShowFrame(int index);
        int CurrentFrameId() const;

        void RefreshWatches();
        void Evaluate(cb::shared_ptr<DapWatch> watch, const std::function<void ()> &done = std::function<void ()>());
        void ReadLocals();
        void ReadChildren(cb::shared_ptr<DapWatch> watch);
        void SetChildrenReference(const cb::shared_ptr<DapWatch> &watch, int reference);
        void NotifyWatchesChanged();
        void NotifyPlugins(wxEventType type);

        DapClient m_client;
        wxTimer m_timer;
        State m_state;
        bool m_configured;    ///< The initial breakpoints have been sent.
        bool m_breakAtMain;
        unsigned m_stop;      ///< Counts stops and frame changes, to drop stale answers.
        int m_exitCode;
        long m_attachPid;
        cbProject *m_project;
        wxString m_buildTarget;

        // Launch data, kept while the adapter initializes.
        std::string m_launchRequest;
        Json m_launchArguments;

        std::vector<cb::shared_ptr<DapBreakpoint> > m_breakpoints;
        std::vector<cb::shared_ptr<cbStackFrame> > m_frames;
        std::vector<int> m_frameIds;
        int m_activeFrame;
        std::vector<cb::shared_ptr<cbThread> > m_threads;
        std::vector<int64_t> m_threadIds;
        int64_t m_threadId;

        std::vector<cb::shared_ptr<DapWatch> > m_watches;
        cb::shared_ptr<DapWatch> m_locals;

        wxString m_cursorFile;
        int m_cursorLine;
        std::map<std::string, std::string> m_partialOutput;
};

#endif // DEBUGGER_DAP_H
