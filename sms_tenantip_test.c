#include "sms_tenantip.h"

#include <assert.h>
#include <string.h>

int main(void) {
    char ip[16];
    char short_ip[8] = "keep";

    assert(sms_extract_tenantip("alert <IP>| 10.1.2.3<IP> end", ip, sizeof(ip)) == 0);
    assert(strcmp(ip, "10.1.2.3") == 0);
    assert(sms_extract_tenantip("<IP>| 999.001.2.3<IP>", ip, sizeof(ip)) == 0);
    assert(strcmp(ip, "999.001.2.3") == 0);
    assert(sms_extract_tenantip("<IP>| 1.2.3.4567<IP> <IP>| 1.2.3.4<IP>", ip, sizeof(ip)) == 0);
    assert(strcmp(ip, "1.2.3.4") == 0);
    assert(sms_extract_tenantip("<IP>| 1.2.3<IP>", ip, sizeof(ip)) == -1);
    assert(sms_extract_tenantip("<IP>| 1.2.3.4<IP>", ip, 8) == 0);
    assert(sms_extract_tenantip("<IP>| 10.1.2.3<IP> <IP>| 1.2.3.4<IP>",
                                short_ip, sizeof(short_ip)) == -1);
    assert(strcmp(short_ip, "keep") == 0);
    assert(sms_extract_tenantip("<IP>| 1.2.3.4<IP>", ip, 0) == -1);
    return 0;
}
