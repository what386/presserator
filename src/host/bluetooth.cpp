#include "cli.h"
#include "bluetooth.h"

#include <gio/gio.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <chrono>
#include <vector>

namespace presserator::host {
namespace {

constexpr char kServiceUuid[] = "b7e6a000-8f0d-4c2e-9f53-9e6c32e70d10";
constexpr char kCharacteristicUuid[] = "b7e6a001-8f0d-4c2e-9f53-9e6c32e70d10";
constexpr char kBluezName[] = "org.bluez";
constexpr char kObjectManagerPath[] = "/";
constexpr char kObjectManagerInterface[] = "org.freedesktop.DBus.ObjectManager";

void print_error(const char* action, GError* error) {
    cli::error("%s: %s", action,
                 error != nullptr ? error->message : "unknown D-Bus error");
}

GVariant* get_objects(GDBusConnection* bus, GError** error) {
    GVariant* reply = g_dbus_connection_call_sync(
        bus, kBluezName, kObjectManagerPath, kObjectManagerInterface,
        "GetManagedObjects", nullptr, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
        G_DBUS_CALL_FLAGS_NONE, 15000, nullptr, error);
    if (reply == nullptr) {
        return nullptr;
    }
    GVariant* objects = nullptr;
    g_variant_get(reply, "(@a{oa{sa{sv}}})", &objects);
    g_variant_unref(reply);
    return objects;
}

GVariant* get_properties(GVariant* interfaces, const char* interface_name) {
    return g_variant_lookup_value(interfaces, interface_name, G_VARIANT_TYPE("a{sv}"));
}

bool has_uuid(GVariant* properties, const char* property_name, const char* wanted) {
    GVariant* values = g_variant_lookup_value(properties, property_name, G_VARIANT_TYPE("as"));
    if (values == nullptr) {
        return false;
    }
    bool found = false;
    GVariantIter iter;
    g_variant_iter_init(&iter, values);
    const char* value = nullptr;
    while (g_variant_iter_next(&iter, "&s", &value)) {
        if (g_ascii_strcasecmp(value, wanted) == 0) {
            found = true;
            break;
        }
    }
    g_variant_unref(values);
    return found;
}

bool uuid_equals(GVariant* properties, const char* wanted) {
    const gchar* uuid = nullptr;
    return g_variant_lookup(properties, "UUID", "&s", &uuid) &&
           g_ascii_strcasecmp(uuid, wanted) == 0;
}

std::vector<std::string> find_adapters(GVariant* objects) {
    std::vector<std::string> adapters;
    GVariantIter iter;
    g_variant_iter_init(&iter, objects);
    const char* path = nullptr;
    GVariant* interfaces = nullptr;
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        GVariant* adapter = get_properties(interfaces, "org.bluez.Adapter1");
        g_variant_unref(interfaces);
        if (adapter != nullptr) {
            g_variant_unref(adapter);
            adapters.emplace_back(path);
        }
    }
    return adapters;
}

std::string find_device(GVariant* objects, const char* requested_address, bool paired_only = false) {
    std::string found;
    GVariantIter iter;
    g_variant_iter_init(&iter, objects);
    const char* path = nullptr;
    GVariant* interfaces = nullptr;
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        GVariant* properties = get_properties(interfaces, "org.bluez.Device1");
        g_variant_unref(interfaces);
        if (properties == nullptr) {
            continue;
        }

        bool match = has_uuid(properties, "UUIDs", kServiceUuid);
        if (requested_address != nullptr) {
            const gchar* address = nullptr;
            const bool address_matches = g_variant_lookup(properties, "Address", "&s", &address) &&
                                         g_ascii_strcasecmp(address, requested_address) == 0;
            match = address_matches && (!paired_only || match);
        }

        if (paired_only) {
            gboolean paired = false;
            g_variant_lookup(properties, "Paired", "b", &paired);
            match = match && paired;
        }
        g_variant_unref(properties);
        if (match) {
            if (!paired_only) {
                return path;
            }
            if (!found.empty()) {
                return {};
            }
            found = path;
        }
    }
    return found;
}

struct DeviceState {
    bool paired = false;
    bool bonded = false;
    bool connected = false;
    bool services_resolved = false;
};

DeviceState read_device_state(GVariant* properties) {
    gboolean paired = false;
    gboolean bonded = false;
    gboolean connected = false;
    gboolean services_resolved = false;
    g_variant_lookup(properties, "Paired", "b", &paired);
    if (!g_variant_lookup(properties, "Bonded", "b", &bonded)) {
        bonded = paired;
    }
    g_variant_lookup(properties, "Connected", "b", &connected);
    g_variant_lookup(properties, "ServicesResolved", "b", &services_resolved);
    return {paired != 0, bonded != 0, connected != 0, services_resolved != 0};
}

DeviceState device_state(GVariant* objects, const std::string& device_path) {
    GVariantIter iter;
    g_variant_iter_init(&iter, objects);
    const char* path = nullptr;
    GVariant* interfaces = nullptr;
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        if (device_path != path) {
            g_variant_unref(interfaces);
            continue;
        }
        GVariant* properties = get_properties(interfaces, "org.bluez.Device1");
        g_variant_unref(interfaces);
        DeviceState state;
        if (properties != nullptr) {
            state = read_device_state(properties);
            g_variant_unref(properties);
        }
        return state;
    }
    return {};
}

std::string find_characteristic(GVariant* objects, const std::string& device_path) {
    std::string service_path;
    GVariantIter iter;
    g_variant_iter_init(&iter, objects);
    const char* path = nullptr;
    GVariant* interfaces = nullptr;
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        GVariant* properties = get_properties(interfaces, "org.bluez.GattService1");
        g_variant_unref(interfaces);
        if (properties != nullptr) {
            const gchar* device = nullptr;
            const bool match = uuid_equals(properties, kServiceUuid) &&
                               g_variant_lookup(properties, "Device", "&o", &device) &&
                               device_path == device;
            if (match) {
                service_path = path;
                g_variant_unref(properties);
                break;
            }
            g_variant_unref(properties);
        }
    }
    if (service_path.empty()) {
        return {};
    }

    g_variant_iter_init(&iter, objects);
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        GVariant* properties = get_properties(interfaces, "org.bluez.GattCharacteristic1");
        g_variant_unref(interfaces);
        if (properties != nullptr) {
            const gchar* service = nullptr;
            const bool match = uuid_equals(properties, kCharacteristicUuid) &&
                               g_variant_lookup(properties, "Service", "&o", &service) &&
                               service_path == service;
            g_variant_unref(properties);
            if (match) {
                return path;
            }
        }
    }
    return {};
}

struct KnownDevice {
    std::string address;
    std::string path;
    DeviceState state;
};

std::vector<KnownDevice> known_devices(GVariant* objects, const char* address = nullptr) {
    std::vector<KnownDevice> devices;
    GVariantIter iter;
    g_variant_iter_init(&iter, objects);
    const char* path = nullptr;
    GVariant* interfaces = nullptr;
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        GVariant* properties = get_properties(interfaces, "org.bluez.Device1");
        g_variant_unref(interfaces);
        if (properties == nullptr) {
            continue;
        }
        const gchar* device_address = nullptr;
        if (has_uuid(properties, "UUIDs", kServiceUuid) &&
            g_variant_lookup(properties, "Address", "&s", &device_address) &&
            (address == nullptr || g_ascii_strcasecmp(device_address, address) == 0)) {
            devices.push_back({device_address, path, read_device_state(properties)});
        }
        g_variant_unref(properties);
    }
    return devices;
}

void print_device(GVariant* objects, const KnownDevice& device) {
    const auto& state = device.state;
    const bool ready = state.connected && state.services_resolved &&
                       !find_characteristic(objects, device.path).empty();
    const auto adapter_end = device.path.rfind('/');
    const auto adapter_start = device.path.rfind('/', adapter_end - 1) + 1;
    const auto adapter = device.path.substr(adapter_start, adapter_end - adapter_start);
    std::printf("%s (%s)  paired: %s  bonded: %s  connected: %s  keyboard: %s\n",
                device.address.c_str(), adapter.c_str(), state.paired ? "yes" : "no",
                state.bonded ? "yes" : "no", state.connected ? "yes" : "no",
                ready ? "ready" : "unavailable");
}

bool call_method(GDBusConnection* bus, const char* path, const char* interface_name,
                 const char* method, GVariant* parameters, GError** error,
                 int timeout_ms = 15000) {
    GVariant* reply = g_dbus_connection_call_sync(
        bus, kBluezName, path, interface_name, method, parameters,
        G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, timeout_ms, nullptr, error);
    if (reply == nullptr) {
        return false;
    }
    g_variant_unref(reply);
    return true;
}

bool write_value(GDBusConnection* bus, const std::string& path, const uint8_t* bytes,
                 size_t size, const char* type, GError** error) {
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options, "{sv}", "type", g_variant_new_string(type));
    GVariant* value = g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, bytes, size, sizeof(uint8_t));
    const auto* interface_name = "org.bluez.GattCharacteristic1";
    return call_method(bus, path.c_str(), interface_name, "WriteValue",
                       g_variant_new("(@ay@a{sv})", value, g_variant_builder_end(&options)), error);
}

} // namespace

struct BleTransport::Impl {
    GDBusConnection* bus = nullptr;
    std::string adapter_path;
    std::string device_path;
    std::string characteristic_path;
    bool discovery_started = false;

    GVariant* open_bluez() {
        GError* error = nullptr;
        if (bus == nullptr) {
            bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
            if (bus == nullptr) {
                print_error("connect to the system D-Bus", error);
                g_clear_error(&error);
                return nullptr;
            }
        }
        GVariant* objects = get_objects(bus, &error);
        if (objects == nullptr) {
            print_error("query BlueZ", error);
            g_clear_error(&error);
        }
        return objects;
    }

    ~Impl() {
        if (bus != nullptr) {
            g_object_unref(bus);
        }
    }
};

BleTransport::BleTransport() : impl_(new Impl) {}
BleTransport::~BleTransport() { delete impl_; }

bool BleTransport::connect(const char* optional_address) {
    return connect_device(optional_address, false);
}

bool BleTransport::connect_device(const char* optional_address, bool paired_only) {
    cli::status("Searching for Presserator");
    GError* error = nullptr;
    GVariant* objects = impl_->open_bluez();
    if (objects == nullptr) {
        return false;
    }
    const auto adapters = find_adapters(objects);
    impl_->device_path = find_device(objects, optional_address, paired_only);
    g_variant_unref(objects);
    if (adapters.empty()) {
        cli::error("No BlueZ Bluetooth adapter was found.");
        return false;
    }
    impl_->adapter_path = adapters.front();
    if (paired_only && impl_->device_path.empty()) {
        cli::error("No unique paired Presserator found. Specify its Bluetooth address if multiple devices are paired.");
        return false;
    }

    if (impl_->device_path.empty()) {
        if (!call_method(impl_->bus, impl_->adapter_path.c_str(), "org.bluez.Adapter1",
                         "StartDiscovery", nullptr, &error)) {
            // BlueZ reports InProgress when another program is already scanning.
            g_clear_error(&error);
        } else {
            impl_->discovery_started = true;
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (impl_->device_path.empty() && std::chrono::steady_clock::now() < deadline) {
        objects = get_objects(impl_->bus, &error);
        if (objects == nullptr) {
            print_error("query BlueZ devices", error);
            g_clear_error(&error);
            return false;
        }
        impl_->device_path = find_device(objects, optional_address);
        if (!impl_->device_path.empty()) {
            g_variant_unref(objects);
            break;
        }
        g_variant_unref(objects);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    if (impl_->device_path.empty()) {
        cli::error("No Presserator BLE device found. Check that it is powered and advertising.");
        return false;
    }
    cli::status("Found Presserator");

    objects = get_objects(impl_->bus, &error);
    if (objects == nullptr) {
        print_error("query BlueZ connection state", error);
        g_clear_error(&error);
        return false;
    }
    const DeviceState initial_state = device_state(objects, impl_->device_path);
    g_variant_unref(objects);
    if (!initial_state.paired) {
        if (paired_only) {
            cli::error("Presserator is no longer paired on this host.");
            return false;
        }
        cli::status("Pairing");
        if (!call_method(impl_->bus, impl_->device_path.c_str(), "org.bluez.Device1",
                         "Pair", nullptr, &error, 60000)) {
            print_error("pair with Presserator", error);
            g_clear_error(&error);
            return false;
        }
    }

    // Pair can establish the connection itself; read the current state afterward.
    objects = get_objects(impl_->bus, &error);
    if (objects == nullptr) {
        print_error("query BlueZ connection state", error);
        g_clear_error(&error);
        return false;
    }
    const bool already_connected = device_state(objects, impl_->device_path).connected;
    g_variant_unref(objects);

    cli::status(already_connected ? "Using existing connection" : "Connecting");
    // Make one connection request only and leave existing connections intact.
    if (!already_connected &&
        !call_method(impl_->bus, impl_->device_path.c_str(), "org.bluez.Device1",
                     "Connect", nullptr, &error, 30000)) {
        gchar* remote_error = g_dbus_error_get_remote_error(error);
        const bool connected = remote_error != nullptr &&
                               std::strcmp(remote_error, "org.bluez.Error.AlreadyConnected") == 0;
        g_free(remote_error);
        if (!connected) {
            print_error("connect to Presserator", error);
            g_clear_error(&error);
            return false;
        }
        g_clear_error(&error);
    }

    cli::status("Preparing keyboard connection");
    const auto services_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < services_deadline) {
        objects = get_objects(impl_->bus, &error);
        if (objects == nullptr) {
            print_error("discover Presserator GATT service", error);
            g_clear_error(&error);
            return false;
        }
        const DeviceState state = device_state(objects, impl_->device_path);
        if (!state.connected) {
            g_variant_unref(objects);
            cli::error(
                         "Presserator disconnected before GATT was ready. Check the device's "
                         "Bluetooth pairing in your system settings.");
            return false;
        }
        if (state.services_resolved) {
            impl_->characteristic_path = find_characteristic(objects, impl_->device_path);
        }
        g_variant_unref(objects);
        if (!impl_->characteristic_path.empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    if (impl_->characteristic_path.empty()) {
        cli::error("Presserator did not establish a ready GATT connection.");
        return false;
    }

    if (impl_->discovery_started) {
        call_method(impl_->bus, impl_->adapter_path.c_str(), "org.bluez.Adapter1",
                    "StopDiscovery", nullptr, &error);
        g_clear_error(&error);
        impl_->discovery_started = false;
    }
    cli::status(cli::Tone::Success, "Connected");
    return true;
}

bool BleTransport::status(const char* optional_address) {
    GVariant* objects = impl_->open_bluez();
    if (objects == nullptr) {
        return false;
    }
    const auto devices = known_devices(objects, optional_address);
    if (devices.size() == 1) {
        print_device(objects, devices.front());
    } else if (devices.empty()) {
        cli::error("No matching Presserator known to BlueZ. Use --list to scan nearby.");
    } else {
        cli::error("Multiple Presserators match. Use --list and specify the Bluetooth address.");
    }
    g_variant_unref(objects);
    return devices.size() == 1;
}

bool BleTransport::list() {
    GVariant* objects = impl_->open_bluez();
    if (objects == nullptr) {
        return false;
    }
    const auto adapters = find_adapters(objects);
    if (adapters.empty()) {
        g_variant_unref(objects);
        cli::error("No BlueZ Bluetooth adapter was found.");
        return false;
    }

    std::vector<std::string> scanning;
    bool discovery_active = false;
    GError* error = nullptr;
    cli::status("Scanning for Presserator devices");
    for (const auto& adapter : adapters) {
        if (call_method(impl_->bus, adapter.c_str(), "org.bluez.Adapter1", "StartDiscovery", nullptr, &error)) {
            scanning.push_back(adapter);
            discovery_active = true;
        } else {
            gchar* name = g_dbus_error_get_remote_error(error);
            if (g_strcmp0(name, "org.bluez.Error.InProgress") == 0) {
                discovery_active = true;
            } else {
                cli::error("Could not scan on %s: %s", adapter.c_str(), error->message);
            }
            g_free(name);
            g_clear_error(&error);
        }
    }
    if (discovery_active) {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        g_variant_unref(objects);
        objects = get_objects(impl_->bus, &error);
        if (objects == nullptr) {
            print_error("query discovered devices", error);
            g_clear_error(&error);
        }
    }
    for (const auto& adapter : scanning) {
        call_method(impl_->bus, adapter.c_str(), "org.bluez.Adapter1", "StopDiscovery", nullptr, &error);
        g_clear_error(&error);
    }
    if (objects == nullptr) {
        return false;
    }

    auto devices = known_devices(objects);
    std::sort(devices.begin(), devices.end(), [](const KnownDevice& lhs, const KnownDevice& rhs) {
        return lhs.address == rhs.address ? lhs.path < rhs.path : lhs.address < rhs.address;
    });
    for (const auto& device : devices) {
        print_device(objects, device);
    }
    if (devices.empty()) {
        std::puts("No Presserator devices found.");
    }
    g_variant_unref(objects);
    return discovery_active || !devices.empty();
}

bool BleTransport::unpair(const char* optional_address) {
    if (!connect_device(optional_address, true)) {
        return false;
    }

    GError* error = nullptr;
    const uint8_t command = protocol::kUnpairCommand;
    if (!write_value(impl_->bus, impl_->characteristic_path, &command, sizeof(command), "request", &error)) {
        print_error("Presserator did not confirm unpairing", error);
        g_clear_error(&error);
        return false;
    }

    const std::string adapter = impl_->device_path.substr(0, impl_->device_path.rfind('/'));
    if (!call_method(impl_->bus, adapter.c_str(), "org.bluez.Adapter1", "RemoveDevice",
                     g_variant_new("(o)", impl_->device_path.c_str()), &error)) {
        print_error("Presserator forgot this host, but Linux could not remove the bond", error);
        cli::error("Forget Presserator in your Bluetooth settings to finish unpairing.");
        g_clear_error(&error);
        return false;
    }
    cli::status(cli::Tone::Success, "Unpaired Presserator");
    return true;
}

bool BleTransport::send(const protocol::Packet& packet) {
    if (impl_->bus == nullptr || impl_->characteristic_path.empty()) {
        cli::error("Bluetooth transport is not connected.");
        return false;
    }

    GError* error = nullptr;
    if (!write_value(impl_->bus, impl_->characteristic_path, packet.data(), packet.size(), "command", &error)) {
        print_error("send key state over BLE", error);
        g_clear_error(&error);
        return false;
    }
    return true;
}

} // namespace presserator::host
