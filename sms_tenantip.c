#include "sms_tenantip.h"

#include <string.h>

int sms_extract_tenantip(const char *message, char *out_ip, size_t out_len) {
    const char *marker = message;

    while ((marker = strstr(marker, "<IP>| ")) != NULL) {
        const char *start = marker + 6;
        const char *cursor = start;
        int part;

        for (part = 0; part < 4; part++) {
            int digits = 0;
            while (digits < 3 && *cursor >= '0' && *cursor <= '9') {
                cursor++;
                digits++;
            }
            if (digits == 0) break;
            if (part < 3) {
                if (*cursor != '.') break;
                cursor++;
            }
        }

        if (part == 4 && strncmp(cursor, "<IP>", 4) == 0) {
            size_t length = (size_t)(cursor - start);
            if (length >= out_len) return -1;
            memcpy(out_ip, start, length);
            out_ip[length] = '\0';
            return 0;
        }
        marker++;
    }
    return -1;
}
