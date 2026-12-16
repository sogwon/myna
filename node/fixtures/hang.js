// A mock agent that writes its process id to the file named by the prompt (the last argument), then never answers
require('node:fs').writeFileSync(process.argv[process.argv.length - 1].trim(), String(process.pid));
setInterval(() => {}, 1000);
