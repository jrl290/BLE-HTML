import Foundation
import WebKit

/// Serves the loader built into the app (the repo's loader/ folder, copied into the bundle) at
/// blehtml://app/. Nothing is fetched from the internet.
final class LoaderFiles: NSObject, WKURLSchemeHandler {
    static let scheme = "blehtml"

    /// index.html, with the simulated device in Debug builds launched with -mock (DevOptions).
    static var startURL: URL {
#if DEBUG
        URL(string: "\(scheme)://app/index.html" + DevOptions.query)!
#else
        URL(string: "\(scheme)://app/index.html")!
#endif
    }

    private let root = Bundle.main.bundleURL.appendingPathComponent("loader", isDirectory: true).standardizedFileURL

    private static let types = [
        "html": "text/html; charset=utf-8",
        "js": "text/javascript; charset=utf-8",
        "mjs": "text/javascript; charset=utf-8",
        "css": "text/css; charset=utf-8",
        "json": "application/json",
        "svg": "image/svg+xml",
        "png": "image/png",
    ]

    func webView(_ webView: WKWebView, start task: WKURLSchemeTask) {
        guard let url = task.request.url else { return }
        var path = url.path
        if path.isEmpty || path == "/" { path = "/index.html" }
        var base = root
#if DEBUG
        // -dev <folder>: blehtml://app/dev/... comes from that folder on the Mac.
        if let dev = DevOptions.devRoot, path.hasPrefix("/dev/") {
            base = dev
            path = String(path.dropFirst(4))
        }
#endif
        let file = base.appendingPathComponent(String(path.dropFirst())).standardizedFileURL
        var status = 404
        var data = Data()
        if url.host == "app", file.path.hasPrefix(base.path + "/"), let bytes = try? Data(contentsOf: file) {
            status = 200
            data = bytes
        }
        let headers = [
            "Content-Type": Self.types[file.pathExtension.lowercased()] ?? "application/octet-stream",
            "Content-Length": String(data.count),
            "Cache-Control": "no-cache",
        ]
        task.didReceive(HTTPURLResponse(url: url, statusCode: status, httpVersion: "HTTP/1.1", headerFields: headers)!)
        task.didReceive(data)
        task.didFinish()
    }

    func webView(_ webView: WKWebView, stop task: WKURLSchemeTask) {}
}
