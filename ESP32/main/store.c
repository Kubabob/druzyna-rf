#include "store.h"

#include <stdio.h>
#include <string.h>

#include "nvs.h"

#define NS "csi"

static void calib_key(const uint8_t mac[6], char key[16])
{
    snprintf(key, 16, "c%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

bool store_calib_load(const uint8_t tx_mac[6], dsp_calib_t *c)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    char key[16];
    calib_key(tx_mac, key);
    size_t len = sizeof(*c);
    esp_err_t err = nvs_get_blob(h, key, c, &len);
    nvs_close(h);
    return err == ESP_OK && len == sizeof(*c) && dsp_calib_valid(c);
}

esp_err_t store_calib_save(const uint8_t tx_mac[6], const dsp_calib_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    char key[16];
    calib_key(tx_mac, key);
    err = nvs_set_blob(h, key, c, sizeof(*c));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t store_calib_erase(const uint8_t tx_mac[6])
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    char key[16];
    calib_key(tx_mac, key);
    err = nvs_erase_key(h, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

bool store_gateway_get(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    nvs_get_u8(h, "gw", &v);
    nvs_close(h);
    return v != 0;
}

esp_err_t store_gateway_set(bool on)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(h, "gw", on ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

int store_calib_list(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        printf("nvs links: 0\n");
        return 0;
    }

    nvs_iterator_t it = NULL;
    esp_err_t res = nvs_entry_find_in_handle(h, NVS_TYPE_BLOB, &it);
    int n = 0;
    while (res == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        if (info.key[0] == 'c' && strlen(info.key) == 13) {
            dsp_calib_t c;
            size_t len = sizeof(c);
            if (nvs_get_blob(h, info.key, &c, &len) == ESP_OK && len == sizeof(c) &&
                dsp_calib_valid(&c)) {
                printf("  nvs %s: p_thr=%.5f m=%s thr=%.5f auc=%.2f use=%u n_active=%u\n",
                       info.key + 1, c.p_thr, dsp_feat_name((dsp_feat_id_t)c.m_feat), c.m_thr,
                       c.m_auc, c.m_use, c.n_active);
                n++;
            }
        }
        res = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    nvs_close(h);
    printf("nvs links: %d\n", n);
    return n;
}
