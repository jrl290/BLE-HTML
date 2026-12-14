import CoreBluetooth
import SwiftUI
import WebKit

/// A device seen while the device list is open.
struct FoundDevice: Identifiable {
    let id: UUID
    var name: String
    var rssi: Int
}

/// CoreBluetooth behind web-bluetooth.js. The loader's calls arrive as script messages with a reply
/// (op: requestDevice, connect, disconnect, read, write, notify); notifications and disconnections go
/// back through window.__blehtmlNative. Only the loader's own frame may call it, and only on devices the
/// user picked from the list.
@MainActor
final class BluetoothBridge: NSObject, ObservableObject {
    typealias Reply = (Any?, String?) -> Void

    /// The device list is open.
    @Published var picking = false
    @Published private(set) var found: [FoundDevice] = []
    /// Why the list can't fill: Bluetooth off, not allowed, or missing.
    @Published private(set) var stateNote: String?

    weak var webView: WKWebView?

    private var central: CBCentralManager?
    private var pickReply: Reply?
    private var pickServices: [CBUUID] = []
    private var seen: [UUID: CBPeripheral] = [:]        // found while the list is open
    private var picked: [UUID: CBPeripheral] = [:]      // chosen by the user: the loader may use these
    private var connecting: [UUID: Connecting] = [:]
    private var epochs: [UUID: Int] = [:]               // current connection of each device
    private var pending: [UUID: [Pending]] = [:]        // reads, writes and notify changes waiting for their callback

    private struct Connecting {
        let reply: Reply
        var servicesLeft = -1                          // -1 until the services are found
        let timeout: DispatchWorkItem
    }

    private enum Kind { case read, write, notify }

    private struct Pending {
        let kind: Kind
        let characteristic: ObjectIdentifier
        let reply: Reply
    }

    static let shimSource: String = {
        guard let url = Bundle.main.url(forResource: "web-bluetooth", withExtension: "js"),
              let text = try? String(contentsOf: url, encoding: .utf8) else {
            fatalError("web-bluetooth.js is missing from the app bundle")
        }
        return text
    }()

    // MARK: - Device list

    /// The user picked a device in the list.
    func choose(_ id: UUID) {
        guard let reply = pickReply, let p = seen[id] else { return }
        let name = found.first { $0.id == id }?.name ?? p.name ?? ""
        endPick()
        picked[id] = p
        reply(["id": id.uuidString, "name": name], nil)
    }

    /// The list was closed without a choice (Cancel, or swiped away).
    func cancelPick() {
        guard let reply = pickReply else { return }
        endPick()
        reply(nil, "NotFoundError: User cancelled the requestDevice() chooser.")
    }

    private func endPick() {
        pickReply = nil
        picking = false
        if central?.isScanning == true { central?.stopScan() }
        seen = seen.filter { picked[$0.key] != nil }
        found = []
    }

    private func startScan() {
        guard let c = central, pickReply != nil else { return }
        stateNote = Self.note(for: c.state)
        if c.state == .poweredOn, !c.isScanning {
            c.scanForPeripherals(withServices: pickServices, options: [CBCentralManagerScanOptionAllowDuplicatesKey: true])
        }
    }

    private static func note(for state: CBManagerState) -> String? {
        switch state {
        case .poweredOn: return nil
        case .poweredOff: return "Bluetooth is off. Turn it on in Control Center or Settings."
        case .unauthorized: return "This app may not use Bluetooth. Allow it in Settings > Privacy & Security > Bluetooth."
        case .unsupported: return "This iPhone or iPad has no Bluetooth LE."
        default: return "Starting Bluetooth…"
        }
    }

    // MARK: - Helpers

    private static func uuidString(_ u: CBUUID) -> String {
        let s = u.uuidString.lowercased()
        switch s.count {
        case 4: return "0000" + s + "-0000-1000-8000-00805f9b34fb"
        case 8: return s + "-0000-1000-8000-00805f9b34fb"
        default: return s
        }
    }

    private func characteristic(_ body: [String: Any]) throws -> (CBPeripheral, CBCharacteristic) {
        guard let idText = body["device"] as? String, let id = UUID(uuidString: idText), let p = picked[id] else {
            throw BridgeError("NotFoundError: Unknown device.")
        }
        guard p.state == .connected else { throw BridgeError("NetworkError: GATT Server is disconnected.") }
        let service = (body["service"] as? String ?? "").lowercased()
        let char = (body["characteristic"] as? String ?? "").lowercased()
        guard let s = p.services?.first(where: { Self.uuidString($0.uuid) == service }),
              let c = s.characteristics?.first(where: { Self.uuidString($0.uuid) == char }) else {
            throw BridgeError("NotFoundError: No characteristic \(char) in service \(service).")
        }
        return (p, c)
    }

    private func enqueue(_ p: CBPeripheral, _ kind: Kind, _ c: CBCharacteristic, _ reply: @escaping Reply) {
        pending[p.identifier, default: []].append(Pending(kind: kind, characteristic: ObjectIdentifier(c), reply: reply))
    }

    private func dequeue(_ p: CBPeripheral, _ kind: Kind, _ c: CBCharacteristic) -> Reply? {
        guard let i = pending[p.identifier]?.firstIndex(where: { $0.kind == kind && $0.characteristic == ObjectIdentifier(c) }) else {
            return nil
        }
        return pending[p.identifier]?.remove(at: i).reply
    }

    private func emit(_ function: String, _ args: [Any]) {
        webView?.callAsyncJavaScript("if (window.__blehtmlNative) window.__blehtmlNative.\(function)(...args);",
                                     arguments: ["args": args], in: nil, in: .page, completionHandler: nil)
    }

    private func finishConnect(_ p: CBPeripheral) {
        guard let c = connecting.removeValue(forKey: p.identifier) else { return }
        c.timeout.cancel()
        let epoch = (epochs[p.identifier] ?? 0) + 1
        epochs[p.identifier] = epoch
        let services: [[String: Any]] = (p.services ?? []).map { s in
            ["uuid": Self.uuidString(s.uuid), "characteristics": (s.characteristics ?? []).map { Self.uuidString($0.uuid) }]
        }
        c.reply(["epoch": epoch, "services": services], nil)
    }

    private func failConnect(_ p: CBPeripheral, _ message: String) {
        guard let c = connecting.removeValue(forKey: p.identifier) else { return }
        c.timeout.cancel()
        c.reply(nil, message)
    }
}

private struct BridgeError: Error {
    let message: String
    init(_ message: String) { self.message = message }
}

// MARK: - Script messages

extension BluetoothBridge: WKScriptMessageHandlerWithReply {
    func userContentController(_ controller: WKUserContentController, didReceive message: WKScriptMessage,
                               replyHandler: @escaping @MainActor @Sendable (Any?, String?) -> Void) {
        // A device page runs in a sandboxed frame of its own and must never reach Bluetooth.
        guard message.frameInfo.isMainFrame, message.frameInfo.securityOrigin.protocol == LoaderFiles.scheme else {
            replyHandler(nil, "SecurityError: Bluetooth is only available to the loader.")
            return
        }
        guard let body = message.body as? [String: Any], let op = body["op"] as? String else {
            replyHandler(nil, "TypeError: Bad message.")
            return
        }
        do {
            try handle(op, body, replyHandler)
        } catch let e as BridgeError {
            replyHandler(nil, e.message)
        } catch {
            replyHandler(nil, "NetworkError: \(error.localizedDescription)")
        }
    }

    private func handle(_ op: String, _ body: [String: Any], _ reply: @escaping Reply) throws {
        switch op {
        case "requestDevice":
            guard pickReply == nil else { throw BridgeError("InvalidStateError: The device list is already open.") }
#if DEBUG
            if let demo = DevOptions.demoDevices {          // a list for screenshots; choosing does nothing
                pickReply = reply
                found = demo
                stateNote = nil
                picking = true
                break
            }
#endif
            let services = (body["services"] as? [String] ?? []).map { CBUUID(string: $0) }
            if central == nil { central = CBCentralManager(delegate: self, queue: .main) }   // asks for Bluetooth access the first time
            pickReply = reply
            pickServices = services
            found = []
            picking = true
            startScan()

        case "connect":
            guard let idText = body["device"] as? String, let id = UUID(uuidString: idText), let p = picked[id], let c = central else {
                throw BridgeError("NotFoundError: Unknown device.")
            }
            guard c.state == .poweredOn else { throw BridgeError("NetworkError: \(Self.note(for: c.state) ?? "Bluetooth is not ready.")") }
            guard connecting[id] == nil else { throw BridgeError("NetworkError: Already connecting.") }
            let timeout = DispatchWorkItem { [weak self] in
                guard let self else { return }
                self.failConnect(p, "NetworkError: Connection attempt failed.")
                self.central?.cancelPeripheralConnection(p)
            }
            connecting[id] = Connecting(reply: reply, timeout: timeout)
            DispatchQueue.main.asyncAfter(deadline: .now() + 20, execute: timeout)
            p.delegate = self
            if p.state == .connected {
                p.discoverServices(nil)
            } else {
                c.connect(p)
            }

        case "disconnect":
            if let idText = body["device"] as? String, let id = UUID(uuidString: idText), let p = picked[id] {
                central?.cancelPeripheralConnection(p)
            }
            reply(nil, nil)

        case "read":
            let (p, c) = try characteristic(body)
            enqueue(p, .read, c, reply)
            p.readValue(for: c)

        case "write":
            let (p, c) = try characteristic(body)
            guard let text = body["data"] as? String, let data = Data(base64Encoded: text) else {
                throw BridgeError("TypeError: Bad data.")
            }
            if body["response"] as? Bool ?? true {
                enqueue(p, .write, c, reply)
                p.writeValue(data, for: c, type: .withResponse)
            } else {
                p.writeValue(data, for: c, type: .withoutResponse)
                reply(nil, nil)
            }

        case "notify":
            let (p, c) = try characteristic(body)
            enqueue(p, .notify, c, reply)
            p.setNotifyValue(body["on"] as? Bool ?? true, for: c)

        default:
            throw BridgeError("NotSupportedError: \(op) is not supported.")
        }
    }
}

// MARK: - CoreBluetooth (on the main queue)

extension BluetoothBridge: @preconcurrency CBCentralManagerDelegate {
    func centralManagerDidUpdateState(_ c: CBCentralManager) {
        if pickReply != nil {
            startScan()
        }
        if c.state != .poweredOn {
            for p in picked.values { centralManager(c, didDisconnectPeripheral: p, error: nil) }
        }
    }

    func centralManager(_ c: CBCentralManager, didDiscover p: CBPeripheral, advertisementData: [String: Any], rssi: NSNumber) {
        guard pickReply != nil else { return }
        let rssi = rssi.intValue == 127 ? -100 : rssi.intValue     // 127: not available
        let name = advertisementData[CBAdvertisementDataLocalNameKey] as? String ?? p.name ?? "Unnamed device"
        seen[p.identifier] = p
        if let i = found.firstIndex(where: { $0.id == p.identifier }) {
            found[i].rssi = rssi
            if found[i].name == "Unnamed device" { found[i].name = name }
        } else {
            found.append(FoundDevice(id: p.identifier, name: name, rssi: rssi))
        }
    }

    func centralManager(_ c: CBCentralManager, didConnect p: CBPeripheral) {
        guard connecting[p.identifier] != nil else {
            c.cancelPeripheralConnection(p)            // the attempt timed out meanwhile
            return
        }
        p.discoverServices(nil)
    }

    func centralManager(_ c: CBCentralManager, didFailToConnect p: CBPeripheral, error: Error?) {
        failConnect(p, "NetworkError: Connection failed\(error.map { ": \($0.localizedDescription)" } ?? ".")")
    }

    func centralManager(_ c: CBCentralManager, didDisconnectPeripheral p: CBPeripheral, error: Error?) {
        failConnect(p, "NetworkError: The device disconnected.")
        for op in pending.removeValue(forKey: p.identifier) ?? [] {
            op.reply(nil, "NetworkError: GATT Server is disconnected.")
        }
        if let epoch = epochs[p.identifier] {
            emit("disconnected", [p.identifier.uuidString, epoch])
        }
    }
}

extension BluetoothBridge: @preconcurrency CBPeripheralDelegate {
    func peripheral(_ p: CBPeripheral, didDiscoverServices error: Error?) {
        guard var c = connecting[p.identifier] else { return }
        if let error {
            failConnect(p, "NetworkError: \(error.localizedDescription)")
            central?.cancelPeripheralConnection(p)
            return
        }
        let services = p.services ?? []
        c.servicesLeft = services.count
        connecting[p.identifier] = c
        if services.isEmpty { finishConnect(p) }
        for s in services { p.discoverCharacteristics(nil, for: s) }
    }

    func peripheral(_ p: CBPeripheral, didDiscoverCharacteristicsFor s: CBService, error: Error?) {
        guard var c = connecting[p.identifier], c.servicesLeft > 0 else { return }
        c.servicesLeft -= 1
        connecting[p.identifier] = c
        if c.servicesLeft == 0 { finishConnect(p) }
    }

    func peripheral(_ p: CBPeripheral, didUpdateValueFor c: CBCharacteristic, error: Error?) {
        if let reply = dequeue(p, .read, c) {
            if let error {
                reply(nil, "NetworkError: \(error.localizedDescription)")
            } else {
                reply((c.value ?? Data()).base64EncodedString(), nil)
            }
            return
        }
        guard error == nil, let value = c.value, let s = c.service else { return }
        emit("value", [p.identifier.uuidString, Self.uuidString(s.uuid), Self.uuidString(c.uuid), value.base64EncodedString()])
    }

    func peripheral(_ p: CBPeripheral, didWriteValueFor c: CBCharacteristic, error: Error?) {
        guard let reply = dequeue(p, .write, c) else { return }
        reply(nil, error.map { "NetworkError: \($0.localizedDescription)" })
    }

    func peripheral(_ p: CBPeripheral, didUpdateNotificationStateFor c: CBCharacteristic, error: Error?) {
        guard let reply = dequeue(p, .notify, c) else { return }
        reply(nil, error.map { "NetworkError: \($0.localizedDescription)" })
    }
}
