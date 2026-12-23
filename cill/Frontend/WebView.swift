import AppKit
import WebKit

// Cill Milestone 6: optional embedded WebView subsystem.
// WKWebView is a separate trust boundary: page JavaScript can only
// reach Flint through the restricted bridge below (allowlisted
// commands, typed replies). Remote pages get no direct backend access.

final class CillBridge {
    // Pure command logic (unit-testable without a web view).
    // Returns nil for anything not allowlisted.
    func handleCommand(_ message: [String: Any]) -> String? {
        guard let cmd = message["cmd"] as? String else { return nil }
        switch cmd {
        case "ping":
            return "pong"
        case "counter":
            return String(cill_counter_next())
        case "upper":
            guard let text = message["text"] as? String else { return nil }
            return String(cString: cill_upper(text)!)
        default:
            return nil
        }
    }
}

final class WebViewNode: CillNode, WKNavigationDelegate, WKScriptMessageHandler {
    let bridge = CillBridge()
    private(set) var webView: WKWebView?

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let view = ctx.obtain(key) { () -> NSView in
            let config = WKWebViewConfiguration()
            let contentController = WKUserContentController()
            contentController.add(self, name: "cillBridge")
            config.userContentController = contentController
            let wv = WKWebView(frame: NSRect(x: 0, y: 0, width: 640, height: 360), configuration: config)
            wv.navigationDelegate = self
            wv.translatesAutoresizingMaskIntoConstraints = false
            wv.widthAnchor.constraint(equalToConstant: 640).isActive = true
            wv.heightAnchor.constraint(equalToConstant: 360).isActive = true
            return wv
        }
        webView = view as? WKWebView
        attach(view)
        parent.addSubviewIfNeeded(view)
        return view
    }

    func load(urlString: String) {
        guard let url = URL(string: urlString) else { return }
        webView?.load(URLRequest(url: url))
    }

    func loadHTML(_ html: String) {
        webView?.loadHTMLString(html, baseURL: nil)
    }

    // Navigation policy: http/https/about/data/file allowed; every
    // other scheme (custom app schemes, ftp, tel, ...) is cancelled.
    static func decidePolicy(for url: URL?) -> WKNavigationActionPolicy {
        guard let scheme = url?.scheme?.lowercased() else { return .cancel }
        switch scheme {
        case "http", "https", "about", "data", "file":
            return .allow
        default:
            return .cancel
        }
    }

    func webView(_ webView: WKWebView, decidePolicyFor navigationAction: WKNavigationAction, decisionHandler: @escaping (WKNavigationActionPolicy) -> Void) {
        decisionHandler(Self.decidePolicy(for: navigationAction.request.url))
    }

    func userContentController(_ userContentController: WKUserContentController, didReceive message: WKScriptMessage) {
        guard let dict = message.body as? [String: Any],
              let reply = bridge.handleCommand(dict),
              let webView else { return }
        let escaped = reply
            .replacingOccurrences(of: "\\", with: "\\\\")
            .replacingOccurrences(of: "'", with: "\\'")
        webView.evaluateJavaScript("window.__cillReply && window.__cillReply('\(escaped)')", completionHandler: nil)
    }
}
