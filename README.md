# Code::Blocks for Mac (Apple Silicon)

An unofficial native arm64 port of [Code::Blocks](https://www.codeblocks.org) 25.03, the open source C/C++ IDE.

## Screenshots

![Editor](screenshots/editor.png)

![Editor settings](screenshots/settings.png)

## Install

Download the app from this repository's Releases page and move `CodeBlocks.app` to Applications.

The app is not notarized by Apple. If macOS blocks it, open **System Settings → Privacy & Security** and choose **Open Anyway**.

- Requires an Apple Silicon Mac. Built and tested on macOS 27 only; older versions are not expected to work.
- To compile programs, install Apple's Command Line Tools: `xcode-select --install`.
- To debug, choose **Debug → Active debuggers → LLDB (DAP)** and enable Developer Mode once: `sudo DevToolsSecurity -enable`.

## How we did it

- **Build:** compiled the 25.03 source with Apple Clang against Homebrew's wxWidgets 3.2.
- **App bundle:** fixed `bundle.sh.in` so it copies every needed library into the app and signs it.
- **Debugging:** wrote a new plugin, `source/src/plugins/debugger_dap`, that talks to Apple's `lldb-dap`.
- **Mac fixes:** shortcuts that clashed with macOS, zoom shortcuts, flatter panel headers, and Settings windows that fit the screen.

To build it yourself (in a folder path without spaces):

```bash
brew install wxwidgets@3.2 pkgconf
```

```bash
./build.sh
```

The app is created at `build/app/CodeBlocks.app`.

## Known limits

- Only the core plugins and the LLDB debugger are built; the contributed plugins are not.
- The debugger is new and covers the basics: breakpoints, stepping, call stack and watches.
- Toolbars and many dialogs still look like other platforms.

## Credits

- [The Code::Blocks Team](https://www.codeblocks.org), authors of Code::Blocks. See [source/AUTHORS](source/AUTHORS).
- [wxWidgets](https://www.wxwidgets.org), the interface toolkit.
- [LLVM / LLDB](https://lldb.llvm.org), the debugger.
- [JSON for Modern C++](https://github.com/nlohmann/json) by Niels Lohmann.
- The Mac port changes were made with [Claude Code](https://claude.com/claude-code).

## License

GPL version 3, like Code::Blocks. See [LICENSE](LICENSE). Some parts carry their own licenses, noted in their source files. This port was modified from the 25.03 release in December 2026.
