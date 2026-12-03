// xbox-clone-init
// Makes the HS-X0304 "For Xbox One Wired Controller" clone (USB 045e:02ea) work on macOS.
//
// The clone stays silent until it gets the GIP "identify" packet plus a specific ACK (the
// xpad "zeroplus" init: https://github.com/paroj/xpad/issues/161). Apple's XboxGamepad
// driver never sends those, but it forwards its output reports to the controller as raw
// packets, so we send them through the driver itself. Apple's driver keeps ownership, and
// GameController.framework / Apple Arcade see a normal Xbox controller.
import Foundation
import IOKit.hid

setvbuf(stdout, nil, _IOLBF, 0)
let stamp = ISO8601DateFormatter()
func log(_ s: String) { print("\(stamp.string(from: Date())) \(s)") }

let initPackets: [(name: String, report: Int, bytes: [UInt8])] = [
    ("power-on", 5, [0x05, 0x20, 0x01, 0x01, 0x00]),
    ("s-init",   5, [0x05, 0x20, 0x02, 0x0f, 0x06]),
    ("identify", 5, [0x04, 0x20, 0x01, 0x00, 0x00]),   // GIP identify, sent via report 5
]
let zeroplusAck: [UInt8] = [0x01, 0x20, 0x01, 0x09, 0x00, 0x1e, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00]

var present = Set<UInt64>()
var inputConfirmed = Set<UInt64>()
var buffers: [UInt64: UnsafeMutablePointer<UInt8>] = [:]

func registryID(_ d: IOHIDDevice) -> UInt64 {
    var id: UInt64 = 0
    IORegistryEntryGetRegistryEntryID(IOHIDDeviceGetService(d), &id)
    return id
}
func send(_ d: IOHIDDevice, _ report: Int, _ bytes: [UInt8]) -> IOReturn {
    var b = bytes
    return IOHIDDeviceSetReport(d, kIOHIDReportTypeOutput, CFIndex(report), &b, b.count)
}
func initialise(_ d: IOHIDDevice) {
    let id = registryID(d)
    guard present.contains(id) else { return }
    for p in initPackets {
        let r = send(d, p.report, p.bytes)
        if r != kIOReturnSuccess { log(String(format: "controller 0x%llx: %@ failed (0x%08x)", id, p.name, r)); return }
    }
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.2) {
        guard present.contains(id) else { return }
        let r = send(d, 1, zeroplusAck)
        log(String(format: "controller 0x%llx: init sent (%@)", id, r == kIOReturnSuccess ? "ok" : String(format: "ack failed 0x%08x", r)))
    }
}

let manager = IOHIDManagerCreate(kCFAllocatorDefault, IOOptionBits(kIOHIDOptionsTypeNone))
IOHIDManagerSetDeviceMatching(manager, [kIOHIDVendorIDKey: 0x045e, kIOHIDProductIDKey: 0x02ea] as CFDictionary)
IOHIDManagerRegisterDeviceMatchingCallback(manager, { _, _, _, d in
    let id = registryID(d)
    present.insert(id)
    log(String(format: "controller 0x%llx connected", id))
    let buf = UnsafeMutablePointer<UInt8>.allocate(capacity: 64)
    buffers[id] = buf
    IOHIDDeviceRegisterInputReportCallback(d, buf, 64, { ctx, _, sender, _, reportID, _, _ in
        guard reportID == 32, let sender = sender else { return }
        let dev = Unmanaged<IOHIDDevice>.fromOpaque(sender).takeUnretainedValue()
        let id = registryID(dev)
        if !inputConfirmed.contains(id) { inputConfirmed.insert(id); log(String(format: "controller 0x%llx: input is flowing", id)) }
    }, nil)
    // Give Apple's driver a moment to finish its own setup first.
    DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { initialise(d) }
}, nil)
IOHIDManagerRegisterDeviceRemovalCallback(manager, { _, _, _, d in
    let id = registryID(d)
    present.remove(id); inputConfirmed.remove(id)
    log(String(format: "controller 0x%llx disconnected", id))
}, nil)
IOHIDManagerScheduleWithRunLoop(manager, CFRunLoopGetMain(), CFRunLoopMode.defaultMode.rawValue)
IOHIDManagerOpen(manager, IOOptionBits(kIOHIDOptionsTypeNone))
log("xbox-clone-init running; waiting for 045e:02ea")
RunLoop.main.run()
