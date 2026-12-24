import SwiftUI
import UIKit

struct DeviceSelector: View {
    @EnvironmentObject private var viewModel: GestaltViewModel
    @State private var pendingDevice: GestaltViewModel.Device?

    var body: some View {
        Group {
            selectorHeader

            if viewModel.isDeviceSelectorExpanded {
                Button { select(.iPhone) } label: {
                    deviceRow(localDeviceName,
                              icon: UIDevice.current.userInterfaceIdiom == .pad ? "ipad" : "iphone",
                              status: viewModel.selectedDevice == .iPhone
                                  ? (viewModel.plist == nil ? String(localized: "Not Connected") : String(localized: "Connected"))
                                  : nil,
                              selected: viewModel.selectedDevice == .iPhone,
                              connected: viewModel.selectedDevice == .iPhone && viewModel.plist != nil)
                }
                .buttonStyle(.plain)
                .accessibilityIdentifier("device-selector-iphone")
                .disabled(viewModel.isBusy)
            }
        }
    }

    // Keep presentation modifiers on one stable List row. A Group forwards
    // them to every child, creating competing sheet presentation hosts.
    private var selectorHeader: some View {
        Button {
            withAnimation { viewModel.isDeviceSelectorExpanded.toggle() }
        } label: {
            HStack {
                Label("Devices", systemImage: "externaldrive.connected.to.line.below")
                Spacer()
                Image(systemName: viewModel.isDeviceSelectorExpanded ? "chevron.down" : "chevron.right")
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(.secondary)
            }
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .accessibilityIdentifier("device-selector-toggle")
        .confirmationDialog("Discard Pending Changes?", isPresented: Binding(
            get: { pendingDevice != nil }, set: { if !$0 { pendingDevice = nil } }
        ), titleVisibility: .visible) {
            Button("Discard and Switch", role: .destructive) {
                if let pendingDevice { viewModel.selectDevice(pendingDevice) }
                pendingDevice = nil
            }
            Button("Cancel", role: .cancel) { pendingDevice = nil }
        }

    }

    private var localDeviceName: String {
        AIRegionProfile.currentDeviceMarketingName ?? UIDevice.current.model
    }

    private func select(_ device: GestaltViewModel.Device) {
        guard device != viewModel.selectedDevice else { return }
        if viewModel.isDirty || viewModel.hasStagedTweaks { pendingDevice = device }
        else {
            viewModel.selectDevice(device)
        }
    }

    private func deviceRow(_ title: String, icon: String, status: String?, selected: Bool, connected: Bool) -> some View {
        HStack {
            Label(title, systemImage: icon)
            Spacer()
            if selected && viewModel.isBusy {
                ProgressView().controlSize(.small)
            } else if let status {
                Text(status).font(.subheadline).foregroundStyle(connected ? Color.blue : Color.secondary)
            }
            Image(systemName: "checkmark")
                .foregroundStyle(Color.blue)
                .opacity(selected ? 1 : 0)
                .accessibilityHidden(true)
        }
        .foregroundStyle(.primary)
        .contentShape(Rectangle())
        .accessibilityAddTraits(selected ? .isSelected : [])
    }
}
