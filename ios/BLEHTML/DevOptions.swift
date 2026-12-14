#if DEBUG
import Foundation

/// Launch arguments for the simulator, which has no Bluetooth, and for App Store screenshots. Debug builds
/// only; set them under the scheme's Run > Arguments, or after the bundle ID in `xcrun simctl launch`.
///
///     -mock [display]       the loader's simulated device; "display" shows its PIN on a simulated screen
///     -dev <folder>         serve a folder on the Mac at blehtml://app/dev/ and run its index.html and
///                           sim.js on the simulated device, as tools/serve.py --dev does (simulator only)
///     -screenshots          hide the simulated device's controls; its PIN is printed to the log instead
///     -demo-devices <list>  show "Name:rssi,Name:rssi" in the device list instead of scanning
///     -inject <file>        run a JavaScript file from the Mac in the loader and in the device page's frame
///                           when each has loaded, to tap through a demo (simulator only)
enum DevOptions {
    private static let args = ProcessInfo.processInfo.arguments

    /// The value after a flag, if it has one.
    private static func value(after flag: String) -> String? {
        guard let i = args.firstIndex(of: flag), i + 1 < args.count, !args[i + 1].hasPrefix("-") else { return nil }
        return args[i + 1]
    }

    static let mock = args.contains("-mock")
    static let screenshots = args.contains("-screenshots")
    static let devRoot = value(after: "-dev").map { URL(fileURLWithPath: $0, isDirectory: true).standardizedFileURL }
    static let injectScript = value(after: "-inject").flatMap { try? String(contentsOfFile: $0, encoding: .utf8) }

    /// The loader's query string for these options.
    static var query: String {
        guard mock else { return "" }
        var items = [URLQueryItem(name: "mock", value: value(after: "-mock"))]
        if devRoot != nil {
            items.append(URLQueryItem(name: "page", value: "/dev/index.html"))
            items.append(URLQueryItem(name: "sim", value: "/dev/sim.js"))
        }
        var c = URLComponents()
        c.queryItems = items
        return c.url?.query.map { "?" + $0 } ?? ""
    }

    static let demoDevices: [FoundDevice]? = value(after: "-demo-devices").map { list in
        list.split(separator: ",").map { entry in
            let parts = entry.split(separator: ":")
            return FoundDevice(id: UUID(), name: String(parts[0]), rssi: parts.count > 1 ? Int(parts[1]) ?? -60 : -60)
        }
    }
}
#endif
