// webview <url>: a WKWebView of its own process, without a Dock icon; prints console errors
import AppKit
import WebKit
final class D: NSObject, WKNavigationDelegate, WKScriptMessageHandler {
  func userContentController(_ c: WKUserContentController, didReceive m: WKScriptMessage) { print("page:", m.body) }
  func webView(_ w: WKWebView, didFail n: WKNavigation!, withError e: Error) { print("failed", e) }
  func webViewWebContentProcessDidTerminate(_ w: WKWebView) { print("the content process ended") }
}
setbuf(stdout, nil)
let app = NSApplication.shared
app.setActivationPolicy(.accessory)
let c = WKWebViewConfiguration()
c.websiteDataStore = .nonPersistent()
if CommandLine.arguments.count > 2 { c.websiteDataStore = .default() }
c.mediaTypesRequiringUserActionForPlayback = []
let d = D()
c.userContentController.add(d, name: "log")
c.userContentController.addUserScript(WKUserScript(source: "addEventListener('error',e=>webkit.messageHandlers.log.postMessage(String(e.message)));addEventListener('unhandledrejection',e=>webkit.messageHandlers.log.postMessage(String(e.reason)));", injectionTime: .atDocumentStart, forMainFrameOnly: true))
let w = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 480, height: 320), styleMask: [.borderless], backing: .buffered, defer: false)
let v = WKWebView(frame: w.contentView!.bounds, configuration: c)
v.navigationDelegate = d
v.setValue(false, forKey: "windowOcclusionDetectionEnabled") // other windows may lie on top; the page is not to sleep for that
w.contentView!.addSubview(v)
w.alphaValue = 0.02
w.ignoresMouseEvents = true
w.level = .normal
w.orderBack(nil)
v.load(URLRequest(url: URL(string: CommandLine.arguments[1])!))
app.run()
