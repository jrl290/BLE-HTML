import SwiftUI

@main
struct BLEHTMLApp: App {
    @StateObject private var bridge = BluetoothBridge()

    var body: some Scene {
        WindowGroup {
            LoaderView(bridge: bridge)
                .ignoresSafeArea(.container, edges: .bottom)   // the page's background runs under the home indicator
                .sheet(isPresented: $bridge.picking, onDismiss: { bridge.cancelPick() }) {
                    DevicePicker(bridge: bridge)
                }
        }
    }
}

/// The app's stand-in for Chrome's device chooser: devices advertising the requested service, in the order
/// they were found, with their signal strength.
struct DevicePicker: View {
    @ObservedObject var bridge: BluetoothBridge

    var body: some View {
        NavigationStack {
            List {
                if let note = bridge.stateNote {
                    Text(note).foregroundStyle(.secondary)
                } else if bridge.found.isEmpty {
                    HStack(spacing: 12) {
                        ProgressView()
                        Text("Looking for devices…").foregroundStyle(.secondary)
                    }
                }
                ForEach(bridge.found) { d in
                    Button {
                        bridge.choose(d.id)
                    } label: {
                        HStack {
                            Text(d.name).foregroundStyle(Color.primary)   // .primary in a button is the tint
                            Spacer()
                            Image(systemName: "cellularbars", variableValue: Self.bars(d.rssi))
                                .foregroundStyle(Color.secondary)
                                .accessibilityLabel("Signal \(d.rssi) dBm")
                        }
                    }
                }
            }
            .navigationTitle("Choose a device")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") { bridge.cancelPick() }
                }
            }
        }
        .presentationDetents([.medium, .large])
    }

    /// Signal strength as a fraction of the bars: -90 dBm or less is none, -50 or more is all.
    static func bars(_ rssi: Int) -> Double {
        min(1, max(0, Double(rssi + 90) / 40))
    }
}
