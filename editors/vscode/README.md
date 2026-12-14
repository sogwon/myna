# Myna for VS Code

Syntax highlighting and editor settings for `.myn` files.

- Highlights keywords, types, strings, numbers, `#` comments, and built-in functions and methods
- Shows a prompt block (`/* */`) as text, not as a comment, with `${expr}` highlighted inside it and inside strings
- `#` line comments with the comment shortcut, bracket matching, auto-closing of `{ }`, `[ ]`, `( )`, `" "` and `/* */`
- Two-space indentation for `.myn` files

## Install

Copy or link this folder into the VS Code extensions folder, then restart VS Code.

```sh
ln -s "$(pwd)/editors/vscode" ~/.vscode/extensions/sogwon.myna-1.0.0
```

On Windows the folder is `%USERPROFILE%\.vscode\extensions`.
