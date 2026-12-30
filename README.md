# Claude Usage Tray

A tiny Windows system tray app, written in plain C, that shows your Claude plan usage.

Hover the tray icon to see:

```
5-hour   2% · resets in 4h 35m
Weekly   89% · resets in 19h 35m
Model    Opus 5.5
Version  2.1.318
```

The icon is a gauge. Its ring fills to your highest usage (5-hour or weekly):

| Usage      | Ring color |
|------------|------------|
| below 50%  | green      |
| 50% to 79% | yellow     |
| 80% or more| red        |
| no data    | gray       |

Click the icon for **Recent sessions**, **Refresh now**, **Settings…** and **Exit**.

## Recent sessions

This menu shows the 25 projects you used last in Claude Code. Each project has a submenu:

- **Open Folder**: open the project folder in Explorer
- **New chat**: start a new chat in that folder
- its 3 newest chats: click one to resume it

To search, open the menu and type. The list shows only projects with that text in the project name or in one of the chat titles shown. Press Enter to open the first match, or Esc to clear the search.

Chats open in Windows Terminal, or in a plain console if Windows Terminal is not installed. When you quit Claude, the window stays open in the project folder.

> **Warning:** chats start with `--dangerously-skip-permissions`. Claude does not ask before it runs commands or changes files.

The menu does not show chats that other apps made with the Claude SDK, chats with no messages, and projects whose folder is gone.

## Requirements

- Windows 10 or 11
- [Claude Code](https://docs.claude.com/en/docs/claude-code), logged in with a Claude Pro or Max plan
- To build: MinGW-w64 `gcc` and `windres` on `PATH`

## Download

A ready-built `ClaudeUsageTray.exe` is in this repo. Download it and run it. You do not need to build.

## Build

```bat
build.bat
```

This makes `ClaudeUsageTray.exe`. It needs no extra libraries. It uses only Windows parts: WinHTTP, GDI, Shell, and the registry API.

## Settings

| Setting            | Default | Where it is saved |
|--------------------|---------|-------------------|
| Refresh interval   | 15 min (1 to 1440) | `%APPDATA%\ClaudeUsageTray\config.ini` |
| Start with Windows | off     | `HKCU\Software\Microsoft\Windows\CurrentVersion\Run\ClaudeUsageTray` |

The reset countdowns update every minute without a network call.

## Where the data comes from

| Item    | Source |
|---------|--------|
| 5-hour and weekly usage | `GET https://api.anthropic.com/api/oauth/usage` |
| Model   | `model` in `~/.claude/settings.json`. Aliases like `opus` are changed to the full name (for example `Opus 5.5`) from the `"model"` field in your newest Claude Code session logs. |
| Version | `claude --version` |
| Recent sessions | Folder, title and file time of the session logs in `~/.claude/projects` |

`CLAUDE_CONFIG_DIR` is supported in place of `~/.claude`.

## Security and privacy

- The app reads the Claude Code OAuth access token from `~/.claude/.credentials.json`.
- It sends the token **only** to `api.anthropic.com`, over HTTPS, with normal certificate checks.
- It never writes, logs, or shows the token. It wipes the token from memory after each request.
- It never refreshes or changes your login. If the token expires, open Claude Code once.
- It reads your session logs only on this computer, to find folders, titles and the model name.
- It sends no data anywhere else.

## Limits

- `/api/oauth/usage` is **not** an officially documented Anthropic API. It can change or stop working.
- Windows limits a tray tooltip to 127 characters.

## License

MIT. See [LICENSE](LICENSE).
