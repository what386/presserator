#include "bluetooth.h"

#include <cstring>

#include "esp_log.h"
#include "esp_nimble_hci.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_sm.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "store/config/ble_store_config.h"
#include "host/ble_store.h"

#include "protocol.h"
#include "receiver.h"

extern "C" void ble_store_config_init(void);

namespace {

constexpr char kTag[] = "ble";
constexpr char kDeviceName[] = "Presserator";
constexpr char kPairingMagic[] = "PRSPIN01";
constexpr auto kPairingSubtype = static_cast<esp_partition_subtype_t>(0x40);
constexpr size_t kPasskeyLength = 6;
uint32_t g_passkey = 0;
uint64_t g_pairingGeneration = 0;
uint16_t g_characteristicHandle = 0;
uint16_t g_unpairedConnection = BLE_HS_CONN_HANDLE_NONE;
ble_npl_event g_clearBondsEvent{};
StaticSemaphore_t g_clearBondsStorage;
SemaphoreHandle_t g_clearBondsDone = nullptr;
int g_clearBondsResult = 0;

// UUIDs: b7e6a000-8f0d-4c2e-9f53-9e6c32e70d10 service,
//        b7e6a001-8f0d-4c2e-9f53-9e6c32e70d10 write characteristic.
const ble_uuid128_t kServiceUuid = BLE_UUID128_INIT(
    0x10, 0x0D, 0xE7, 0x32, 0x6C, 0x9E, 0x53, 0x9F,
    0x2E, 0x4C, 0x0D, 0x8F, 0x00, 0xA0, 0xE6, 0xB7);
const ble_uuid128_t kCharacteristicUuid = BLE_UUID128_INIT(
    0x10, 0x0D, 0xE7, 0x32, 0x6C, 0x9E, 0x53, 0x9F,
    0x2E, 0x4C, 0x0D, 0x8F, 0x01, 0xA0, 0xE6, 0xB7);

uint8_t g_ownAddressType = 0;

bool load_pairing_code() {
    const auto* partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                      kPairingSubtype, "pairing");
    constexpr size_t magic_length = sizeof(kPairingMagic) - 1;
    uint8_t record[magic_length + kPasskeyLength + sizeof(g_pairingGeneration)];
    if (partition == nullptr || esp_partition_read(partition, 0, record, sizeof(record)) != ESP_OK ||
        std::memcmp(record, kPairingMagic, magic_length) != 0) {
        return false;
    }
    uint32_t passkey = 0;
    for (size_t i = magic_length; i < magic_length + kPasskeyLength; ++i) {
        if (record[i] < '0' || record[i] > '9') {
            return false;
        }
        passkey = passkey * 10 + (record[i] - '0');
    }
    g_passkey = passkey;
    std::memcpy(&g_pairingGeneration, record + magic_length + kPasskeyLength,
                sizeof(g_pairingGeneration));
    return true;
}

void enter_passkey(const ble_gap_event& event) {
    const uint16_t handle = event.passkey.conn_handle;
    ble_sm_io io{};
    io.action = BLE_SM_IOACT_DISP;
    io.passkey = g_passkey;
    if (event.passkey.params.action != io.action || ble_sm_inject_io(handle, &io) != 0) {
        ESP_LOGW(kTag, "Could not use passkey entry for pairing");
        (void)ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
    }
}

int store_authenticated_bond(int type, const ble_store_value* value) {
    if ((type == BLE_STORE_OBJ_TYPE_OUR_SEC || type == BLE_STORE_OBJ_TYPE_PEER_SEC) &&
        (!value->sec.authenticated || !value->sec.sc)) {
        return BLE_HS_EAUTHEN;
    }
    return ble_store_config_write(type, value);
}

int forget_connected_peer(uint16_t handle) {
    if (handle == g_unpairedConnection) {
        return 0;
    }

    ble_gap_conn_desc connection{};
    if (ble_gap_conn_find(handle, &connection) != 0 || !connection.sec_state.bonded) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }

    // Keep the encrypted link up long enough for the client to receive the write response.
    const int rc = ble_store_util_delete_peer(&connection.peer_id_addr);
    if (rc != 0) {
        ESP_LOGE(kTag, "Could not forget Bluetooth peer: %d", rc);
        return BLE_ATT_ERR_UNLIKELY;
    }
    g_unpairedConnection = handle;
    presserator::client::protocol_reset();
    return 0;
}

int key_state_access(uint16_t handle, uint16_t, ble_gatt_access_ctxt* context, void*) {
    if (context == nullptr || context->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }

    uint8_t packet[presserator::protocol::kPacketSize];
    uint16_t length = 0;
    const int rc = ble_hs_mbuf_to_flat(context->om, packet, sizeof(packet), &length);
    if (rc != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (length == 1 && packet[0] == presserator::protocol::kUnpairCommand) {
        return forget_connected_peer(handle);
    }
    if (handle == g_unpairedConnection) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }
    if (length != sizeof(packet)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    const esp_err_t err = presserator::client::protocol_receive(packet, length);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Key report was not sent to USB: %s", esp_err_to_name(err));
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    return 0;
}

const ble_gatt_chr_def kGattCharacteristics[] = {
    {
        .uuid = &kCharacteristicUuid.u,
        .access_cb = key_state_access,
        .arg = nullptr,
        .descriptors = nullptr,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP |
                 BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
        .min_key_size = 16,
        .val_handle = &g_characteristicHandle,
        .cpfd = nullptr,
    },
    {.uuid = nullptr, .access_cb = nullptr, .arg = nullptr, .descriptors = nullptr,
     .flags = 0, .min_key_size = 0, .val_handle = nullptr, .cpfd = nullptr},
};

const ble_gatt_svc_def kGattServices[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &kServiceUuid.u,
        .includes = nullptr,
        .characteristics = kGattCharacteristics,
    },
    {.type = 0, .uuid = nullptr, .includes = nullptr, .characteristics = nullptr},
};

void start_advertising() {
    ble_hs_adv_fields fields{};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = &kServiceUuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    if (ble_gap_adv_set_fields(&fields) != 0) {
        ESP_LOGE(kTag, "Failed to set BLE advertisement fields");
        return;
    }

    ble_hs_adv_fields response{};
    response.name = reinterpret_cast<const uint8_t*>(kDeviceName);
    response.name_len = sizeof(kDeviceName) - 1;
    response.name_is_complete = 1;
    if (ble_gap_adv_rsp_set_fields(&response) != 0) {
        ESP_LOGE(kTag, "Failed to set BLE scan response fields");
        return;
    }

    ble_gap_adv_params params{};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    const int rc = ble_gap_adv_start(g_ownAddressType, nullptr, BLE_HS_FOREVER,
                                     &params,
                                     [](ble_gap_event* event, void*) -> int {
                                         switch (event->type) {
                                         case BLE_GAP_EVENT_CONNECT:
                                             if (event->connect.status == 0) {
                                                 ESP_LOGI(kTag, "BLE client connected");
                                             } else {
                                                 start_advertising();
                                             }
                                             break;
                                         case BLE_GAP_EVENT_DISCONNECT:
                                             ESP_LOGI(kTag, "BLE client disconnected");
                                             if (event->disconnect.conn.conn_handle == g_unpairedConnection) {
                                                 g_unpairedConnection = BLE_HS_CONN_HANDLE_NONE;
                                             }
                                             presserator::client::protocol_reset();
                                             start_advertising();
                                             break;
                                         case BLE_GAP_EVENT_ADV_COMPLETE:
                                             start_advertising();
                                             break;
                                         case BLE_GAP_EVENT_PASSKEY_ACTION:
                                             enter_passkey(*event);
                                             break;
                                         case BLE_GAP_EVENT_ENC_CHANGE: {
                                             ble_gap_conn_desc connection{};
                                             const uint16_t handle = event->enc_change.conn_handle;
                                             if (event->enc_change.status == 0 &&
                                                 ble_gap_conn_find(handle, &connection) == 0 &&
                                                 !connection.sec_state.authenticated) {
                                                 (void)ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
                                             }
                                             break;
                                         }
                                         default:
                                             break;
                                         }
                                         return 0;
                                     },
                                     nullptr);
    if (rc != 0) {
        ESP_LOGE(kTag, "Failed to start BLE advertising: %d", rc);
    } else {
        ESP_LOGI(kTag, "Advertising BLE key input service as %s", kDeviceName);
    }
}

void on_reset(int reason) {
    g_unpairedConnection = BLE_HS_CONN_HANDLE_NONE;
    ESP_LOGE(kTag, "BLE host reset: %d", reason);
}

void host_task(void*) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}

int unpair_saved_peers() {
    if (!ble_hs_synced()) {
        return BLE_HS_ENOTSYNCED;
    }

    const ble_store_key key{};
    while (true) {
        ble_store_value value{};
        int rc = ble_store_read(BLE_STORE_OBJ_TYPE_OUR_SEC, &key, &value);
        if (rc == BLE_HS_ENOENT) {
            // Also remove peer keys left by an incomplete bond.
            rc = ble_store_read(BLE_STORE_OBJ_TYPE_PEER_SEC, &key, &value);
        }
        if (rc == BLE_HS_ENOENT) {
            return 0;
        }
        if (rc != 0) {
            return rc;
        }

        rc = ble_gap_unpair(&value.sec.peer_addr);
        if (rc != 0) {
            return rc;
        }
    }
}

esp_err_t update_pairing_generation() {
    nvs_handle_t handle;
    esp_err_t err = nvs_open("presserator", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    uint64_t previous_generation = 0;
    err = nvs_get_u64(handle, "pairing_gen", &previous_generation);
    if (err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && previous_generation != g_pairingGeneration)) {
        // A reprovisioned code must also revoke bonds made with the old code.
        const int rc = unpair_saved_peers();
        if (rc == 0) {
            err = nvs_set_u64(handle, "pairing_gen", g_pairingGeneration);
            if (err == ESP_OK) {
                err = nvs_commit(handle);
            }
        } else {
            ESP_LOGE(kTag, "Could not revoke previous Bluetooth bonds: %d", rc);
            err = ESP_FAIL;
        }
    }
    nvs_close(handle);
    return err;
}

void on_sync() {
    const int rc = ble_hs_id_infer_auto(0, &g_ownAddressType);
    if (rc != 0) {
        ESP_LOGE(kTag, "Could not determine BLE address type: %d", rc);
        return;
    }
    const esp_err_t err = update_pairing_generation();
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Could not activate pairing code: %s", esp_err_to_name(err));
        return;
    }
    start_advertising();
}

void clear_bonds_on_host(ble_npl_event*) {
    g_clearBondsResult = unpair_saved_peers();
    xSemaphoreGive(g_clearBondsDone);
}

} // namespace

esp_err_t bluetooth_init() {
    if (!load_pairing_code()) {
        ESP_LOGW(kTag, "Bluetooth disabled until a pairing code is provisioned");
        return ESP_OK;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }

    err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "NimBLE initialization failed: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_sc_only = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set(kDeviceName);

    int rc = ble_gatts_count_cfg(kGattServices);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(kGattServices);
    }
    if (rc != 0) {
        ESP_LOGE(kTag, "BLE GATT service setup failed: %d", rc);
        return ESP_FAIL;
    }

    ble_store_config_init();
    ble_hs_cfg.store_write_cb = store_authenticated_bond;
    g_clearBondsDone = xSemaphoreCreateBinaryStatic(&g_clearBondsStorage);
    ble_npl_event_init(&g_clearBondsEvent, clear_bonds_on_host, nullptr);
    nimble_port_freertos_init(host_task);
    return ESP_OK;
}

esp_err_t bluetooth_clear_bonds() {
    if (g_clearBondsDone == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    // Run alongside NimBLE's pairing events so bond storage isn't modified concurrently.
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &g_clearBondsEvent);
    xSemaphoreTake(g_clearBondsDone, portMAX_DELAY);
    if (g_clearBondsResult != 0) {
        ESP_LOGE(kTag, "Could not clear Bluetooth bonds: %d", g_clearBondsResult);
        return ESP_FAIL;
    }
    ESP_LOGI(kTag, "Cleared Bluetooth bonds");
    return ESP_OK;
}
