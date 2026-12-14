// A mock agent for tests: answers with its arguments as a JSON list, so a test can check
// that a prompt reached the program exactly as written (quotes, backslashes, line breaks, ...).
// A prompt that starts with "SLEEP <seconds> " is answered after that delay.
const args = process.argv.slice(2);
const wait = /^SLEEP (\d+(?:\.\d+)?) /.exec(args[args.length - 1] || "");
setTimeout(() => process.stdout.write(JSON.stringify(args) + "\n"), wait ? Number(wait[1]) * 1000 : 0);
