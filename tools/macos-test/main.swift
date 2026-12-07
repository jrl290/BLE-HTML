// Checks a BLE-HTML device from a Mac without a browser: finds it by the service UUID, reads Info, downloads
// the bundle and checks its SHA-256, sends a Channel message before authorizing (expects "not-authorized")
// and a made-up token (expects ok: false). With --fail-check it then runs a PIN check and answers
// it wrongly (expects ok: false; this counts towards the device's lock-out). With --idle-timing it starts
// a led-timing check and never presses (also expects ok: false). With --hold it stays connected without
// authorizing, and expects the device to send an "expired" error and disconnect (SPEC.md 6.5, 2 minutes in
// the reference implementation). Further options, for testing several clients at once:
//   --no-writes     with --hold: subscribe and stay connected without writing to Auth or Channel (a Mac
//                   that has not paired with the device would otherwise show a pairing alert)
//   --pin-file F    after the token, pass a PIN check, reading the PIN from file F (a test build prints it
//                   on its console; something else has to copy it into F); then stay connected
//   --send TEXT     once authorized, send TEXT as a Channel message
//   --secs N        give up after N seconds (default 60, 200 with --hold)
//   --scan-only N   only count the device's advertising reports for N seconds
// Build with build.sh.
import Foundation
import CoreBluetooth
import CryptoKit

func U(_ n: String) -> CBUUID { CBUUID(string: "7DDF01\(n)-0CAA-49D0-97C5-47B9D74B27CF") }
let SVC = U("00"), INFO = U("01"), BUNDLE = U("02"), AUTH = U("03"), CHAN = U("04")
let T0 = Date()
func arg(_ name: String) -> String? {
    let a = CommandLine.arguments
    guard let i = a.firstIndex(of: name), i + 1 < a.count else { return nil }
    return a[i + 1]
}
func log(_ s: String) { print(String(format: "%7.3f ", Date().timeIntervalSince(T0)) + s); fflush(stdout) }
func done(_ code: Int32) -> Never { log("exit \(code)"); exit(code) }

final class Test: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    var cm: CBCentralManager!
    var p: CBPeripheral?
    var ch: [CBUUID: CBCharacteristic] = [:]
    var size = 0, sha = ""
    var bundle = Data()
    var tBundle = Date()
    var seqOut: [CBUUID: UInt8] = [AUTH: 0, CHAN: 0]
    var inBuf: [CBUUID: Data] = [AUTH: Data(), CHAN: Data()]
    var subscribed = Set<CBUUID>()
    let wrongAnswer = CommandLine.arguments.contains("--fail-check")
    let hold = CommandLine.arguments.contains("--hold")
    let noWrites = CommandLine.arguments.contains("--no-writes")
    let pinFile = arg("--pin-file"), sendText = arg("--send")
    let scanOnly = arg("--scan-only").flatMap(Double.init)
    var expired = false, authorized = false

    override init() { super.init(); cm = CBCentralManager(delegate: self, queue: nil) }

    func centralManagerDidUpdateState(_ c: CBCentralManager) {
        log("bluetooth state \(c.state.rawValue)")
        switch c.state {
        case .poweredOn:
            c.scanForPeripherals(withServices: [SVC], options: [CBCentralManagerScanOptionAllowDuplicatesKey: true]); log("scanning")
            if let s = scanOnly {
                DispatchQueue.main.asyncAfter(deadline: .now() + s) { log("\(self.reports) advertising reports in \(s) s"); done(0) }
            }
        case .unauthorized: log("this app is not allowed to use Bluetooth"); done(2)
        case .poweredOff: log("Bluetooth is off"); done(2)
        default: break
        }
    }
    var reports = 0
    func centralManager(_ c: CBCentralManager, didDiscover p: CBPeripheral, advertisementData a: [String: Any], rssi: NSNumber) {
        reports += 1
        if scanOnly != nil { if reports == 1 { log("first report: RSSI \(rssi) dBm") }; return }
        if reports <= 4 || a[CBAdvertisementDataLocalNameKey] != nil && self.p == nil {
            log("report \(reports): name \(p.name ?? "?"), adv name \(a[CBAdvertisementDataLocalNameKey] ?? "none"), RSSI \(rssi) dBm, keys \(a.keys.sorted())")
        }
        if self.p == nil {
            self.p = p; p.delegate = self
            DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) {
                log("\(self.reports) advertising reports in 2 s; connecting")
                c.stopScan(); c.connect(p)
            }
        }
    }
    func centralManager(_ c: CBCentralManager, didConnect p: CBPeripheral) { log("connected"); p.discoverServices([SVC]) }
    func centralManager(_ c: CBCentralManager, didFailToConnect p: CBPeripheral, error: Error?) { log("connect failed: \(String(describing: error))"); done(3) }
    func centralManager(_ c: CBCentralManager, didDisconnectPeripheral p: CBPeripheral, error: Error?) {
        log("disconnected: \(String(describing: error))")
        done(hold && expired || authorized ? 0 : 4)
    }

    func peripheral(_ p: CBPeripheral, didDiscoverServices e: Error?) {
        guard let s = p.services?.first(where: { $0.uuid == SVC }) else { log("service missing \(String(describing: e))"); done(5) }
        p.discoverCharacteristics(nil, for: s)
    }
    func peripheral(_ p: CBPeripheral, didDiscoverCharacteristicsFor s: CBService, error e: Error?) {
        for c in s.characteristics ?? [] { ch[c.uuid] = c; log("char \(c.uuid.uuidString.prefix(8)) props 0x\(String(c.properties.rawValue, radix: 16))") }
        log("max write: \(p.maximumWriteValueLength(for: .withResponse)) with response, \(p.maximumWriteValueLength(for: .withoutResponse)) without (MTU \(p.maximumWriteValueLength(for: .withoutResponse) + 3))")
        p.readValue(for: ch[INFO]!)
    }
    func peripheral(_ p: CBPeripheral, didUpdateNotificationStateFor c: CBCharacteristic, error e: Error?) {
        if let e = e { log("subscribe \(c.uuid.uuidString.prefix(8)) failed: \(e)"); done(6) }
        log("subscribed \(c.uuid.uuidString.prefix(8))")
        subscribed.insert(c.uuid)
        if c.uuid == BUNDLE {
            tBundle = Date()
            p.writeValue(Data(count: 8), for: c, type: .withResponse)  // offset 0, length 0 (to the end)
        } else if subscribed.contains(AUTH) && subscribed.contains(CHAN) {
            if noWrites { log("holding the connection without writing"); return }
            log("sending a Channel message before authorizing (want an error)")
            send(CHAN, Data("hello before auth".utf8))
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) {
                self.sendJSON(["op": "token", "token": String(repeating: "0", count: 32)])
            }
        }
    }
    func peripheral(_ p: CBPeripheral, didWriteValueFor c: CBCharacteristic, error e: Error?) {
        log("write \(c.uuid.uuidString.prefix(8)) " + (e.map { "failed: \($0)" } ?? "ok"))
    }
    func peripheral(_ p: CBPeripheral, didUpdateValueFor c: CBCharacteristic, error e: Error?) {
        if let e = e { log("value \(c.uuid.uuidString.prefix(8)) error: \(e)"); return }
        guard let v = c.value else { return }
        switch c.uuid {
        case INFO:
            log("info (\(v.count) bytes): \(String(decoding: v, as: UTF8.self))")
            let j = (try? JSONSerialization.jsonObject(with: v)) as? [String: Any] ?? [:]
            let b = j["bundle"] as? [String: Any] ?? [:]
            size = b["size"] as? Int ?? 0; sha = b["sha256"] as? String ?? ""
            p.setNotifyValue(true, for: ch[BUNDLE]!)
        case BUNDLE:
            let off = Int(v[v.startIndex]) | Int(v[v.startIndex+1]) << 8 | Int(v[v.startIndex+2]) << 16 | Int(v[v.startIndex+3]) << 24
            if off != bundle.count { log("bundle gap: chunk at \(off), have \(bundle.count)"); done(7) }
            bundle.append(v.dropFirst(4))
            if bundle.count >= size {
                let dt = Date().timeIntervalSince(tBundle)
                let got = SHA256.hash(data: bundle).map { String(format: "%02x", $0) }.joined()
                log(String(format: "bundle %d bytes in %.2f s (%.1f kB/s), chunk %d bytes, sha256 %@", bundle.count, dt, Double(bundle.count) / dt / 1000, v.count, got == sha ? "matches" : "MISMATCH \(got)"))
                if got != sha { done(8) }
                p.setNotifyValue(true, for: ch[AUTH]!)
                p.setNotifyValue(true, for: ch[CHAN]!)
            }
        case AUTH, CHAN:
            let h = v[v.startIndex]
            inBuf[c.uuid]!.append(v.dropFirst())
            if h & 0x80 == 0 { return }
            let m = inBuf[c.uuid]!; inBuf[c.uuid] = Data()
            let text = String(decoding: m, as: UTF8.self)
            log("\(c.uuid == AUTH ? "auth" : "channel") <- \(text)")
            if c.uuid == AUTH { onAuth(text) }
        default: break
        }
    }

    func onAuth(_ text: String) {
        let j = (try? JSONSerialization.jsonObject(with: Data(text.utf8))) as? [String: Any] ?? [:]
        switch j["op"] as? String {
        case "error":
            if hold && j["error"] as? String == "expired" { expired = true; log("expired: waiting for the device to disconnect"); return }
            if j["error"] as? String != "not-authorized" { done(0) }
        case "token":
            if pinFile != nil { try? Data().write(to: URL(fileURLWithPath: pinFile!)); sendJSON(["op": "start", "method": "pin"]) }
            else if hold { log("holding the connection without authorizing") }
            else if wrongAnswer { sendJSON(["op": "start", "method": "pin"]) }
            else if CommandLine.arguments.contains("--idle-timing") { sendJSON(["op": "start", "method": "led-timing"]) }
            else { done(0) }
        case "shown":
            if pinFile != nil { answerFromFile(round: j["round"] as? Int ?? 1, tries: 0) }
            else { sendJSON(["op": "answer", "digit": 1]) }  // blinked digits are 2-9, so every digit is wrong
        case "result":
            if pinFile != nil && j["ok"] as? Bool == true {
                authorized = true
                log("authorized; staying connected")
                if let s = sendText { log("channel -> \(s)"); send(CHAN, Data(s.utf8)) }
                return
            }
            done(0)
        default: break
        }
    }
    // The PIN is the file's last line of digits; waits up to 20 s for it to appear.
    func answerFromFile(round: Int, tries: Int) {
        let text = (try? String(contentsOfFile: pinFile!, encoding: .utf8)) ?? ""
        let pin = text.split(separator: "\n").last.map(String.init)?.filter(\.isNumber) ?? ""
        if pin.count >= round, let d = Int(String(Array(pin)[round - 1])) {
            if round == 1 { log("PIN from the file: \(pin)") }
            sendJSON(["op": "answer", "digit": d]); return
        }
        if tries >= 100 { log("no PIN in \(pinFile!)"); done(10) }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.2) { self.answerFromFile(round: round, tries: tries + 1) }
    }
    func sendJSON(_ o: [String: Any]) {
        let d = try! JSONSerialization.data(withJSONObject: o)
        log("auth -> \(String(decoding: d, as: UTF8.self))")
        send(AUTH, d)
    }
    func send(_ u: CBUUID, _ d: Data) {
        var at = 0
        repeat {
            let n = min(179, d.count - at)
            var f = Data([seqOut[u]! & 0x7f | (at + n == d.count ? 0x80 : 0)])
            f.append(d.subdata(in: at..<at + n))
            seqOut[u]! &+= 1
            p!.writeValue(f, for: ch[u]!, type: .withResponse)
            at += n
        } while at < d.count
    }
}

let t = Test()
let secs = arg("--secs").flatMap(Double.init) ?? (CommandLine.arguments.contains("--hold") ? 200 : 60)
DispatchQueue.main.asyncAfter(deadline: .now() + secs) { log(t.authorized ? "time is up (still connected)" : "timed out"); done(t.authorized ? 0 : 9) }
RunLoop.main.run()
_ = t
