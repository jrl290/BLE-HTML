import SwiftUI
import WebKit

/// The loader in a web view, with web-bluetooth.js injected into its frame and the bridge behind it.
struct LoaderView: UIViewRepresentable {
    let bridge: BluetoothBridge

    func makeCoordinator() -> Coordinator { Coordinator() }

    func makeUIView(context: Context) -> WKWebView {
        let config = WKWebViewConfiguration()
        config.setURLSchemeHandler(LoaderFiles(), forURLScheme: LoaderFiles.scheme)
        let content = config.userContentController
        content.addScriptMessageHandler(bridge, contentWorld: .page, name: "blehtml")
        content.addUserScript(WKUserScript(source: BluetoothBridge.shimSource, injectionTime: .atDocumentStart,
                                           forMainFrameOnly: true))
        // The page does not zoom: iOS would zoom in on a text field whose font is under 16 px and stay zoomed,
        // and two quick taps on one PIN key would zoom too. (iOS's Zoom accessibility feature still works.)
        content.addUserScript(WKUserScript(source: """
            const viewport = document.querySelector('meta[name=viewport]');
            if (viewport && !/maximum-scale/.test(viewport.content)) viewport.content += ', maximum-scale=1';
            """, injectionTime: .atDocumentEnd, forMainFrameOnly: true))
#if DEBUG
        // The loader's console warnings and errors in Xcode's log.
        content.add(context.coordinator, name: "console")
        content.addUserScript(WKUserScript(source: """
            for (const level of ['warn', 'error']) {
              const original = console[level];
              console[level] = (...a) => {
                try { window.webkit.messageHandlers.console.postMessage(level + ': ' + a.map(String).join(' ')); } catch {}
                original.apply(console, a);
              };
            }
            addEventListener('error', (e) => window.webkit.messageHandlers.console.postMessage('uncaught: ' + e.message));
            """, injectionTime: .atDocumentStart, forMainFrameOnly: true))
        if DevOptions.screenshots {
            // The simulated device's controls stay out of the picture; its PIN goes to the log.
            content.addUserScript(WKUserScript(source: """
                const style = document.createElement('style');
                style.textContent = '#mock-tools { display: none !important; }';
                document.head.append(style);
                const screen = document.getElementById('mock-screen');
                new MutationObserver(() => {
                  if (screen.textContent) window.webkit.messageHandlers.console.postMessage('PIN ' + screen.textContent);
                }).observe(screen, { childList: true, characterData: true, subtree: true });
                """, injectionTime: .atDocumentEnd, forMainFrameOnly: true))
        }
        if let script = DevOptions.injectScript {
            content.addUserScript(WKUserScript(source: script, injectionTime: .atDocumentEnd, forMainFrameOnly: false))
        }
#endif
        let web = WKWebView(frame: .zero, configuration: config)
        web.navigationDelegate = context.coordinator
        web.uiDelegate = context.coordinator
        web.allowsBackForwardNavigationGestures = false
#if DEBUG
        web.isInspectable = true                    // Safari > Develop on the Mac
#endif
        bridge.webView = web
        web.load(URLRequest(url: LoaderFiles.startURL))
        return web
    }

    func updateUIView(_ web: WKWebView, context: Context) {}

    final class Coordinator: NSObject, WKNavigationDelegate, WKUIDelegate, WKScriptMessageHandler {
        // Only the built-in loader, and the device page's srcdoc frame (about:srcdoc), may load.
        func webView(_ web: WKWebView, decidePolicyFor action: WKNavigationAction,
                     decisionHandler: @escaping @MainActor @Sendable (WKNavigationActionPolicy) -> Void) {
            let scheme = action.request.url?.scheme ?? ""
            decisionHandler(scheme == LoaderFiles.scheme || scheme == "about" ? .allow : .cancel)
        }

        func webViewWebContentProcessDidTerminate(_ web: WKWebView) {
            web.load(URLRequest(url: LoaderFiles.startURL))
        }

        func userContentController(_ controller: WKUserContentController, didReceive message: WKScriptMessage) {
            NSLog("loader %@", "\(message.body)")     // Xcode's console, and the simulator's log
        }

        // alert(), confirm() and prompt() from the loader or a device page (its sandbox allows modals).

        func webView(_ web: WKWebView, runJavaScriptAlertPanelWithMessage message: String,
                     initiatedByFrame frame: WKFrameInfo, completionHandler: @escaping @MainActor @Sendable () -> Void) {
            let a = UIAlertController(title: nil, message: message, preferredStyle: .alert)
            a.addAction(UIAlertAction(title: "OK", style: .default) { _ in completionHandler() })
            present(a, from: web) ?? completionHandler()
        }

        func webView(_ web: WKWebView, runJavaScriptConfirmPanelWithMessage message: String,
                     initiatedByFrame frame: WKFrameInfo, completionHandler: @escaping @MainActor @Sendable (Bool) -> Void) {
            let a = UIAlertController(title: nil, message: message, preferredStyle: .alert)
            a.addAction(UIAlertAction(title: "Cancel", style: .cancel) { _ in completionHandler(false) })
            a.addAction(UIAlertAction(title: "OK", style: .default) { _ in completionHandler(true) })
            present(a, from: web) ?? completionHandler(false)
        }

        func webView(_ web: WKWebView, runJavaScriptTextInputPanelWithPrompt prompt: String, defaultText: String?,
                     initiatedByFrame frame: WKFrameInfo, completionHandler: @escaping @MainActor @Sendable (String?) -> Void) {
            let a = UIAlertController(title: nil, message: prompt, preferredStyle: .alert)
            a.addTextField { $0.text = defaultText }
            a.addAction(UIAlertAction(title: "Cancel", style: .cancel) { _ in completionHandler(nil) })
            a.addAction(UIAlertAction(title: "OK", style: .default) { _ in completionHandler(a.textFields?.first?.text) })
            present(a, from: web) ?? completionHandler(nil)
        }

        /// Presents over whatever is on top; nil if there is nothing to present from.
        private func present(_ a: UIAlertController, from web: WKWebView) -> Void? {
            guard var top = web.window?.rootViewController else { return nil }
            while let next = top.presentedViewController { top = next }
            top.present(a, animated: true)
            return ()
        }
    }
}
