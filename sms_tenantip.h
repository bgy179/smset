#ifndef SMSET_SMS_TENANTIP_H
#define SMSET_SMS_TENANTIP_H

#include <stddef.h>

int sms_extract_tenantip(const char *message, char *out_ip, size_t out_len);

#endif
