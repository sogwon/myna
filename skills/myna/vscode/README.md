# Myna for VS Code

Syntax highlighting and editor settings for `.myn` files.

- Highlights keywords, types, strings, numbers, `#` comments, built-in functions and methods, variables, function parameters, and the agent named in `ask(name)`
- Shows a prompt block (`/* */`) as text, not as a comment, in a color of its own where the theme has one for raw text
- Marks `${` and `}` inside prompts and strings, and colors what is between them as code
- `#` line comments with the comment shortcut, bracket matching, auto-closing of `{ }`, `[ ]`, `( )`, `" "` and `/* */`
- Two-space indentation for `.myn` files

## Install

Run the install script, then restart VS Code.

```sh
sh skills/myna/scripts/install-vscode.sh                                              # macOS, Linux
powershell -ExecutionPolicy Bypass -File skills\myna\scripts\install-vscode.ps1       # Windows
```

It copies this folder into the VS Code extensions folder (`~/.vscode/extensions`).
