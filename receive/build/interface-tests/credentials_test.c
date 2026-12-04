
#include <assert.h>
#include <stdio.h>
#include "wifi_credentials.h"
int main(void) {
    char ssid32[33], ssid33[34], pass63[64], psk64[65], invalid64[65], pass65[66];
    memset(ssid32, 's', 32); ssid32[32] = 0;
    memset(ssid33, 's', 33); ssid33[33] = 0;
    memset(pass63, 'p', 63); pass63[63] = 0;
    memset(psk64, 'a', 64); psk64[64] = 0;
    memset(invalid64, 'g', 64); invalid64[64] = 0;
    memset(pass65, 'a', 65); pass65[65] = 0;
    assert(!wifi_credentials_valid(NULL, "12345678"));
    assert(!wifi_credentials_valid("ap", NULL));
    assert(!wifi_credentials_valid("", "12345678"));
    assert(!wifi_credentials_valid(ssid33, "12345678"));
    assert(wifi_credentials_valid(ssid32, "12345678"));
    assert(wifi_credentials_valid("ap", ""));
    assert(!wifi_credentials_valid("ap", "1234567"));
    assert(wifi_credentials_valid("ap", "12345678"));
    assert(wifi_credentials_valid("ap", pass63));
    assert(wifi_credentials_valid("ap", psk64));
    assert(!wifi_credentials_valid("ap", invalid64));
    assert(!wifi_credentials_valid("ap", pass65));
    puts("PASS: 12 credential boundary cases");
    return 0;
}
