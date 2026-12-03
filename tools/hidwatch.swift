// hidwatch: shows what Apple's XboxGamepad driver receives from a 045e:02ea controller.
// Decodes GIP input reports (report ID 32) into buttons, triggers and sticks, and logs
// connect/disconnect events. Needs no root access.
//
// Build: swiftc -O hidwatch.swift -o hidwatch
// Usage: ./hidwatch [seconds]      (default 30)
import Foundation
import IOKit.hid

setvbuf(stdout, nil, _IONBF, 0)
let duration = Double(CommandLine.arguments.dropFirst().first ?? "") ?? 30
let t0 = Date()
func ts() -> String { String(format: "%6.1fs", Date().timeIntervalSince(t0)) }
func hex(_ b: [UInt8]) -> String { b.map { String(format: "%02x", $0) }.joined(separator: " ") }
func regid(_ d: IOHIDDevice) -> String {
    var id: UInt64 = 0
    IORegistryEntryGetRegistryEntryID(IOHIDDeviceGetService(d), &id)
    return String(format: "0x%llx", id)
}

var reports = 0, inputs = 0
var last = [UInt8]()
let buf = UnsafeMutablePointer<UInt8>.allocate(capacity: 256)

func describe(_ id: UInt32, _ b: [UInt8]) -> String {
    var line = "report \(id): " + hex(Array(b.prefix(20)))
    guard id == 32, b.count >= 18 else { return line }
    let p = Array(b[4...])
    func s16(_ i: Int) -> Int { Int(Int16(bitPattern: UInt16(p[i]) | UInt16(p[i + 1]) << 8)) }
    let n0 = ["sync", "?", "MENU", "VIEW", "A", "B", "X", "Y"]
    let n1 = ["UP", "DOWN", "LEFT", "RIGHT", "LB", "RB", "LS", "RS"]
    var names: [String] = []
    for i in 0..<8 {
        if p[0] & (1 << i) != 0 { names.append(n0[i]) }
        if p[1] & (1 << i) != 0 { names.append(n1[i]) }
    }
    line += "  -> \(names.isEmpty ? "(no buttons)" : names.joined(separator: " "))"
    line += " LT=\(Int(p[2]) | Int(p[3]) << 8) RT=\(Int(p[4]) | Int(p[5]) << 8)"
    line += " L=(\(s16(6)),\(s16(8))) R=(\(s16(10)),\(s16(12)))"
    return line
}

let mgr = IOHIDManagerCreate(kCFAllocatorDefault, IOOptionBits(kIOHIDOptionsTypeNone))
IOHIDManagerSetDeviceMatching(mgr, [kIOHIDVendorIDKey: 0x045e, kIOHIDProductIDKey: 0x02ea] as CFDictionary)
IOHIDManagerRegisterDeviceMatchingCallback(mgr, { _, _, _, d in
    print("\(ts()) CONNECTED    \(regid(d))")
    IOHIDDeviceRegisterInputReportCallback(d, buf, 256, { _, _, _, _, id, rpt, len in
        reports += 1
        if id == 32 { inputs += 1 }
        let bytes = Array(UnsafeBufferPointer(start: rpt, count: len))
        if bytes != last { last = bytes; print("\(ts()) \(describe(id, bytes))") }
    }, nil)
}, nil)
IOHIDManagerRegisterDeviceRemovalCallback(mgr, { _, _, _, d in
    print("\(ts()) DISCONNECTED \(regid(d))")
}, nil)
IOHIDManagerScheduleWithRunLoop(mgr, CFRunLoopGetMain(), CFRunLoopMode.defaultMode.rawValue)
IOHIDManagerOpen(mgr, IOOptionBits(kIOHIDOptionsTypeNone))
print("\(ts()) watching 045e:02ea for \(Int(duration)) s; press buttons / move sticks")
DispatchQueue.main.asyncAfter(deadline: .now() + duration) {
    print("\(ts()) total reports: \(reports), input reports (id 32): \(inputs)")
    exit(0)
}
RunLoop.main.run()
