# Myna for VS Code

Syntax highlighting and editor settings for `.myn` files.

- Highlights keywords, types, strings, numbers, `#` comments, and built-in functions and methods
- Shows a prompt block (`/* */`) as text, not as a comment, with `${expr}` highlighted inside it and inside strings
- `#` line comments with the comment shortcut, bracket matching, auto-closing of `{ }`, `[ ]`, `( )`, `" "` and `/* */`
- Two-space indentation for `.myn` files

## Install

Run the install script, then restart VS Code.

```sh
sh skills/myna/scripts/install-vscode.sh                                              # macOS, Linux
powershell -ExecutionPolicy Bypass -File skills\myna\scripts\install-vscode.ps1       # Windows
```

It copies this folder into the VS Code extensions folder (`~/.vscode/extensions`).
