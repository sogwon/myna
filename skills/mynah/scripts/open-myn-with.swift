// Make an app the default for opening .myn files on macOS (same as Finder: Get Info > Open with > Change All).
// Usage: swift open-myn-with.swift [/path/to/App.app]     default: /Applications/Visual Studio Code.app
import AppKit

let appPath = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "/Applications/Visual Studio Code.app"
guard FileManager.default.fileExists(atPath: appPath) else {
  print("App not found: \(appPath)")
  exit(1)
}

// The setting is made through a sample file, because .myn has no registered type of its own.
let sample = FileManager.default.temporaryDirectory.appendingPathComponent("mynah-sample-\(getpid()).myn")
try? "print(\"hello\")\n".write(to: sample, atomically: true, encoding: .utf8)
defer { try? FileManager.default.removeItem(at: sample) }

let done = DispatchSemaphore(value: 0)
var failure: String? = nil
NSWorkspace.shared.setDefaultApplication(at: URL(fileURLWithPath: appPath), toOpenFileAt: sample) { error in
  failure = error?.localizedDescription
  done.signal()
}
if done.wait(timeout: .now() + 20) == .timedOut { failure = "timed out" }

let now = NSWorkspace.shared.urlForApplication(toOpen: sample)?.path ?? "none"
if let failure = failure { print("Failed: \(failure)"); exit(1) }
print(".myn files now open with: \(now)")
exit(now == appPath ? 0 : 1)
