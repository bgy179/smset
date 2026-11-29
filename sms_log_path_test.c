#include "sms_log_path.h"

#include <assert.h>
#include <string.h>

int main(void) {
    char path[128];
    assert(sms_resolve_log_path(path, sizeof(path), "C:\\smset",
                                ".\\logs\\service.log") == 0);
    assert(strcmp(path, "C:\\smset\\.\\logs\\service.log") == 0);
    assert(sms_resolve_log_path(path, sizeof(path), "C:\\smset",
                                "service.log") == 0);
    assert(strcmp(path, "C:\\smset\\service.log") == 0);
    assert(sms_resolve_log_path(path, sizeof(path), "C:\\smset",
                                "D:\\logs\\service.log") == 0);
    assert(strcmp(path, "D:\\logs\\service.log") == 0);
    assert(sms_resolve_log_path(path, sizeof(path), "C:\\smset",
                                "\\\\server\\logs\\service.log") == 0);
    assert(strcmp(path, "\\\\server\\logs\\service.log") == 0);
    assert(sms_resolve_log_path(path, 8, "C:\\smset", "service.log") == -1);
    return 0;
}
