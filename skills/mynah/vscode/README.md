# Mynah for VS Code

Syntax highlighting and editor settings for `.myn` files.

- Reserved words and built-in functions in orange, strings in green, `#` comments in gray, as in the code samples on the website
- All other code (names, numbers, operators, brackets) in blue
- Shows the text of a prompt block (`/* */`) in the same gray as a comment
- Shows `${ }` inside prompts and strings in purple, together with the code between the marks
- Shows escapes in strings (`\n`, `\"`) in purple
- `#` line comments with the comment shortcut, bracket matching, auto-closing of `{ }`, `[ ]`, `( )`, `" "` and `/* */`
- Two-space indentation for `.myn` files

## Install

Run the install script, then restart VS Code.

```sh
sh skills/mynah/scripts/install-vscode.sh                                              # macOS, Linux
powershell -ExecutionPolicy Bypass -File skills\mynah\scripts\install-vscode.ps1       # Windows
```

It copies this folder into the VS Code extensions folder (`~/.vscode/extensions`).

## Colors

The colors do not come from the color theme. The extension sets them itself, as default values of the `editor.tokenColorCustomizations` setting in `package.json`.

| | Dark themes | Themes with "Light" in the name |
|---|---|---|
| Reserved words, built-in functions | `#F2B705` | `#C2570A` |
| Strings | `#C9E0A5` | `#567722` |
| `${ }` and the code inside it, escapes in strings | `#D4A5F5` | `#8B3FB8` |
| Comments, prompt text | `#9C9888` | `#9C9888` |
| Other code: names, numbers, operators, brackets | `#9CC7F0` | `#1D5C96` |

The dark orange, green and gray are the ones the website uses. VS Code's own bracket pair colors are turned off for `.myn` files, so that brackets take the colors above. If you set `editor.tokenColorCustomizations` in your own settings, your value replaces these, and `.myn` files take their colors from the theme.
