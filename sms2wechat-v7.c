/********
 * 编译说明 (Windows MinGW / MSYS2 环境下):
 * gcc sms2wechat-v7.c sms_route_command.c sms_tenantip.c -o sms2wechat-v7.exe -I./mysql/include -I./curl/include -L./mysql/lib -L./curl/lib -lmysql -lcurl -lws2_32 -lpthread
 * 运行时需提供 libmysql.dll、libssl-3-x64.dll、libcrypto-3-x64.dll、
 * libcurl-x64.dll、libwinpthread-1.dll 和 Microsoft Visual C++ 运行库。
 ********/

#define _XOPEN_SOURCE 700
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <pthread.h> 

#include <mysql/mysql.h>
#include <curl/curl.h>
#define JSMN_STATIC
#include "jsmn.h"
#include "sms_route_command.h"
#include "sms_tenantip.h"
#include "sms_log_path.h"

// ===================== 配置区 =====================
#define SERVICE_NAME_A     "SmsWechatRouterGateway"
#define SERVICE_DISPLAY    "SMS Reception and Dynamic WeChat Routing Gateway"
#define SERVICE_DESC       "Receives Air780 SMS messages and routes them to WeChat groups by IP, with retry on disconnection"
#define SERVICE_NAME_W     L"SmsWechatRouterGateway"
#define SERVICE_DISPLAY_W  L"SMS Reception and Dynamic WeChat Routing Gateway"
#define SERVICE_DESC_W     L"Receives Air780 SMS messages and routes them to WeChat groups by IP, with retry on disconnection"
#define BAUD_RATE          CBR_115200
#define DB_PORT         3306
#define DB_RETRY_INTERVAL_MS 5000
#define DB_QUERY_RETRY_MAX 1

#define HASH_BUCKET_COUNT    1024
#define MAX_WXID_PER_QUERY   64   
#define RESP_BUF_INIT_SIZE   1024
#define COMMAND_CONFIRMATION_SIZE (64 + SMS_ROUTE_IP_MAX * (SMS_ROUTE_IP_TEXT_MAX + 1))

#define CONFIG_FILENAME      "config.ini"
#define BUF_LEN            1024
#define AT_BUF             (128 * 1024)
#define MAX_COM_NUM        6     
#define AT_TEST_TIMEOUT    400

#define DEFAULT_WECHAT_SEND_API_URL  "http://127.0.0.1:8080/api/sendtxtmsg"
#define DEFAULT_WECHAT_EXEC_SQL_URL  "http://127.0.0.1:8080/api/execSql"
#define DEFAULT_FALLBACK_WXID        "21167291234@chatroom"
#define DEFAULT_DB_HOST              "127.0.0.1"
#define DEFAULT_DB_USER              "root"
#define DEFAULT_DB_PASSWORD          ""
#define DEFAULT_DB_NAME              "alerts"
#define DEFAULT_LOG_PATH             ".\\sms_service.log"
#define DEFAULT_CACHE_REFRESH_INTERVAL_SEC 300
#define DEFAULT_SEGMENT_TIMEOUT_SEC 120
#define DEFAULT_COMMAND_INTERVAL_SEC 60
#define DEFAULT_COMMAND_BATCH_SIZE 100
#define DEFAULT_COMMAND_HTTP_TIMEOUT_SEC 5
#define DEFAULT_CHATROOM_TYPE "【中国移动磐基PaaS平台】zabbix 监控"

// ===================== 数据结构定义 =====================
typedef struct {
    bool is_concat;
    bool is_16bit_ref;      
    uint16_t ref_num;       
    uint8_t total_parts;
    uint8_t part_num;
    char sender[32];
    uint8_t msg_data[1400]; 
    size_t data_len;
    size_t text_units;
    size_t bit_shift;
    uint8_t dcs;            
} SMSFrame;

typedef struct SMSPartNode {
    uint8_t part_num;
    uint8_t *data;
    size_t data_len;
    size_t text_units;
    size_t bit_shift;
    struct SMSPartNode *next;
} SMSPartNode;

typedef struct PendingSMS {
    char sender[32];
    uint16_t ref_num;
    bool is_16bit_ref;
    uint8_t dcs;
    uint8_t total_parts;
    uint8_t arrived_count;
    time_t first_seen;
    SMSPartNode *parts_head;
    struct PendingSMS *next;
    struct PendingSMS *prev;
} PendingSMS;

typedef struct wxid_node {
    char wxid[128];
    char nickname[256];
    char tenantname[128];
    struct wxid_node *next;
} wxid_node_t;

typedef struct cache_entry {
    char tenantip[64];
    wxid_node_t *wxid_list;      
    struct cache_entry *next;    
} cache_entry_t;

typedef struct {
    cache_entry_t *buckets[HASH_BUCKET_COUNT];
} hash_table_t;

typedef struct {
    char wxids[MAX_WXID_PER_QUERY][128];
    int count;
} wxid_result_t;

typedef struct {
    char* buffer;
    size_t len;
} ResponseData;

typedef struct {
    char wechat_send_api_url[256];
    char wechat_exec_sql_url[256];
    char fallback_wxid[128];
    char db_host[128];
    char db_user[64];
    char db_password[128];
    char db_name[64];
    char log_path[260];
    int cache_refresh_interval_sec;
    int segment_timeout_sec;
    char allowed_senders[1024];
    int command_interval_sec;
    int command_batch_size;
    int command_http_timeout_sec;
    char chatroom_type[256];
} AppConfig;

// ===================== 全局变量 =====================
HANDLE hSerial = INVALID_HANDLE_VALUE;
WCHAR g_ValidComPort[32] = {0}; 
MYSQL* mysql = NULL;
FILE* log_fp = NULL;

SERVICE_STATUS g_ServiceStatus = {0};
SERVICE_STATUS_HANDLE g_hStatusHandle = NULL;
HANDLE g_hStopEvent = NULL;

PendingSMS *pending_queue_head = NULL;
bool g_bDebugMode = false;

static hash_table_t *g_cache = NULL;
static pthread_rwlock_t g_cache_lock = PTHREAD_RWLOCK_INITIALIZER;
static AppConfig g_cfg;
static char g_exe_dir[MAX_PATH] = {0};
static pthread_t g_push_thread;
static pthread_t g_command_thread;
static bool g_push_thread_started = false;
static bool g_command_thread_started = false;
static HANDLE g_cache_thread = NULL;

void WriteLog(const char* fmt, ...);

static void config_set_defaults(void) {
    snprintf(g_cfg.wechat_send_api_url, sizeof(g_cfg.wechat_send_api_url), "%s", DEFAULT_WECHAT_SEND_API_URL);
    snprintf(g_cfg.wechat_exec_sql_url, sizeof(g_cfg.wechat_exec_sql_url), "%s", DEFAULT_WECHAT_EXEC_SQL_URL);
    snprintf(g_cfg.fallback_wxid, sizeof(g_cfg.fallback_wxid), "%s", DEFAULT_FALLBACK_WXID);
    snprintf(g_cfg.db_host, sizeof(g_cfg.db_host), "%s", DEFAULT_DB_HOST);
    snprintf(g_cfg.db_user, sizeof(g_cfg.db_user), "%s", DEFAULT_DB_USER);
    snprintf(g_cfg.db_password, sizeof(g_cfg.db_password), "%s", DEFAULT_DB_PASSWORD);
    snprintf(g_cfg.db_name, sizeof(g_cfg.db_name), "%s", DEFAULT_DB_NAME);
    snprintf(g_cfg.log_path, sizeof(g_cfg.log_path), "%s", DEFAULT_LOG_PATH);
    g_cfg.cache_refresh_interval_sec = DEFAULT_CACHE_REFRESH_INTERVAL_SEC;
    g_cfg.segment_timeout_sec = DEFAULT_SEGMENT_TIMEOUT_SEC;
    g_cfg.allowed_senders[0] = '\0';
    g_cfg.command_interval_sec = DEFAULT_COMMAND_INTERVAL_SEC;
    g_cfg.command_batch_size = DEFAULT_COMMAND_BATCH_SIZE;
    g_cfg.command_http_timeout_sec = DEFAULT_COMMAND_HTTP_TIMEOUT_SEC;
    snprintf(g_cfg.chatroom_type, sizeof(g_cfg.chatroom_type), "%s", DEFAULT_CHATROOM_TYPE);
}

static void init_exe_dir(void) {
    DWORD len = GetModuleFileNameA(NULL, g_exe_dir, sizeof(g_exe_dir));
    if (len == 0 || len >= sizeof(g_exe_dir)) {
        strcpy(g_exe_dir, ".");
        return;
    }

    char *slash = strrchr(g_exe_dir, '\\');
    if (slash) {
        *slash = '\0';
    } else {
        strcpy(g_exe_dir, ".");
    }
}

static void build_path_in_exe_dir(char *out, size_t out_size, const char *name) {
    if (!out || out_size == 0 || !name) return;
    snprintf(out, out_size, "%s\\%s", g_exe_dir[0] ? g_exe_dir : ".", name);
}

static void trim_whitespace(char *s) {
    if (!s) return;

    char *start = s;
    while (*start && isspace((unsigned char)*start)) start++;
    if (start != s) memmove(s, start, strlen(start) + 1);

    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[len - 1] = '\0';
        len--;
    }
}

static void config_apply_kv(const char *key, const char *value) {
    if (!key || !value) return;

    if (_stricmp(key, "WECHAT_SEND_API_URL") == 0) {
        snprintf(g_cfg.wechat_send_api_url, sizeof(g_cfg.wechat_send_api_url), "%s", value);
    } else if (_stricmp(key, "WECHAT_EXEC_SQL_URL") == 0) {
        snprintf(g_cfg.wechat_exec_sql_url, sizeof(g_cfg.wechat_exec_sql_url), "%s", value);
    } else if (_stricmp(key, "FALLBACK_WXID") == 0) {
        snprintf(g_cfg.fallback_wxid, sizeof(g_cfg.fallback_wxid), "%s", value);
    } else if (_stricmp(key, "DB_HOST") == 0) {
        snprintf(g_cfg.db_host, sizeof(g_cfg.db_host), "%s", value);
    } else if (_stricmp(key, "DB_USER") == 0 || _stricmp(key, "DBUSER") == 0) {
        snprintf(g_cfg.db_user, sizeof(g_cfg.db_user), "%s", value);
    } else if (_stricmp(key, "DB_PASSWORD") == 0 || _stricmp(key, "DBPASSWORD") == 0) {
        snprintf(g_cfg.db_password, sizeof(g_cfg.db_password), "%s", value);
    } else if (_stricmp(key, "DB_NAME") == 0 || _stricmp(key, "DBNAME") == 0) {
        snprintf(g_cfg.db_name, sizeof(g_cfg.db_name), "%s", value);
    } else if (_stricmp(key, "LOG_PATH") == 0) {
        snprintf(g_cfg.log_path, sizeof(g_cfg.log_path), "%s", value);
    } else if (_stricmp(key, "CACHE_REFRESH_INTERVAL_SEC") == 0 || _stricmp(key, "CACH_REFRESH_INTERVAL") == 0) {
        int sec = atoi(value);
        if (sec > 0) g_cfg.cache_refresh_interval_sec = sec;
    } else if (_stricmp(key, "SEGMENT_TIMEOUT_SEC") == 0) {
        int sec = atoi(value);
        if (sec > 0) g_cfg.segment_timeout_sec = sec;
    } else if (_stricmp(key, "ALLOWED_SENDERS") == 0) {
        snprintf(g_cfg.allowed_senders, sizeof(g_cfg.allowed_senders), "%s", value);
    } else if (_stricmp(key, "COMMAND_INTERVAL_SEC") == 0 ||
               _stricmp(key, "INTERVAL_SECONDS") == 0) {
        int sec = atoi(value);
        if (sec > 0) g_cfg.command_interval_sec = sec;
    } else if (_stricmp(key, "COMMAND_BATCH_SIZE") == 0) {
        int count = atoi(value);
        if (count > 0) g_cfg.command_batch_size = count;
    } else if (_stricmp(key, "COMMAND_HTTP_TIMEOUT_SEC") == 0) {
        int sec = atoi(value);
        if (sec > 0) g_cfg.command_http_timeout_sec = sec;
    } else if (_stricmp(key, "CHATROOM_TYPE") == 0) {
        snprintf(g_cfg.chatroom_type, sizeof(g_cfg.chatroom_type), "%s", value);
    }
}

static void load_config_file(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return;

    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        trim_whitespace(line);
        if (line[0] == '\0' || line[0] == '#' || line[0] == ';') continue;

        char *eq = strchr(line, '=');
        if (!eq) continue;

        *eq = '\0';
        char *key = line;
        char *value = eq + 1;
        trim_whitespace(key);
        trim_whitespace(value);

        if (key[0] == '\0') continue;
        config_apply_kv(key, value);
    }

    fclose(fp);
}

static void load_config_from_exe_dir(void) {
    char config_path[MAX_PATH];
    build_path_in_exe_dir(config_path, sizeof(config_path), CONFIG_FILENAME);
    load_config_file(config_path);
}

static BOOL SerialWriteAll(HANDLE h, const char *buf, DWORD len) {
    if (h == INVALID_HANDLE_VALUE || buf == NULL) return FALSE;

    DWORD sent_total = 0;
    while (sent_total < len) {
        DWORD sent_now = 0;
        if (!WriteFile(h, buf + sent_total, len - sent_total, &sent_now, NULL))
            return FALSE;
        if (sent_now == 0)
            return FALSE;
        sent_total += sent_now;
    }
    return TRUE;
}

/*
 * Read and accumulate serial bytes until the line is idle for idle_ms, or
 * until total_timeout_ms elapses. Returns TRUE if any byte was received.
 */
static BOOL SerialCollectUntilQuiet(HANDLE h, char *out, size_t out_cap,
                                    DWORD total_timeout_ms, DWORD idle_ms) {
    if (h == INVALID_HANDLE_VALUE || out == NULL || out_cap < 2) return FALSE;

    DWORD start_tick = GetTickCount();
    DWORD last_data_tick = start_tick;
    size_t total = 0;
    BOOL has_data = FALSE;
    DWORD loopCount = 0;

    out[0] = '\0';

    while (GetTickCount() - start_tick < total_timeout_ms) {
        char chunk[BUF_LEN];
        DWORD got = 0;
        DWORD errors = 0;
        COMSTAT st;
        ZeroMemory(&st, sizeof(st));

        loopCount++;

        // Query bytes already queued by the driver to avoid long blocking reads.
        if (!ClearCommError(h, &errors, &st)) {
            Sleep(10);
            continue;
        }

        if (st.cbInQue == 0) {
            if (has_data && (GetTickCount() - last_data_tick >= idle_ms))
                break;
            Sleep(10);
            continue;
        }

        DWORD toRead = (DWORD)(sizeof(chunk) - 1);
        if (st.cbInQue < toRead) toRead = st.cbInQue;
        if (toRead == 0) toRead = 1;

        if (ReadFile(h, chunk, toRead, &got, NULL) && got > 0) {
            has_data = TRUE;
            last_data_tick = GetTickCount();

            size_t copy = (size_t)got;
            if (total + copy >= out_cap)
                copy = out_cap - total - 1;

            if (copy > 0) {
                memcpy(out + total, chunk, copy);
                total += copy;
                out[total] = '\0';
            }

            if (total >= out_cap - 1)
                break;

            continue;
        }

        Sleep(10);
    }

    {
        DWORD elapsed = GetTickCount() - start_tick;
        if (elapsed > (total_timeout_ms + 1500)) {
            WriteLog("[Serial warning] Read took unusually long elapsed=%lu timeout=%lu loop=%lu has_data=%d bytes=%zu",
                     (unsigned long)elapsed,
                     (unsigned long)total_timeout_ms,
                     (unsigned long)loopCount,
                     has_data ? 1 : 0,
                     total);
        }
    }

    return has_data;
}

static void BuildPreview(const char *src, char *dst, size_t dstSize) {
    if (!dst || dstSize == 0) return;
    dst[0] = '\0';
    if (!src) return;

    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 2 < dstSize; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\r') {
            if (j + 2 < dstSize) {
                dst[j++] = '\\';
                dst[j++] = 'r';
            }
        } else if (c == '\n') {
            if (j + 2 < dstSize) {
                dst[j++] = '\\';
                dst[j++] = 'n';
            }
        } else if (isprint(c)) {
            dst[j++] = (char)c;
        } else {
            dst[j++] = '.';
        }
    }
    dst[j] = '\0';
}

// ===================== 基础工具函数 =====================
void WriteLog(const char* fmt, ...) {
    va_list ap;
    time_t now = time(NULL);
    char timestr[64];
    struct tm *local_tm = localtime(&now);
    if (local_tm) strftime(timestr, sizeof(timestr), "%Y-%m-%d %H:%M:%S", local_tm);
    else strcpy(timestr, "UNKNOWN");

    if (g_bDebugMode) {
        va_start(ap, fmt);
        printf("[%s] [DEBUG] ", timestr);
        vprintf(fmt, ap);
        printf("\n");
        fflush(stdout);
        va_end(ap);
    }

    if (!log_fp) return;
    va_start(ap, fmt);
    fprintf(log_fp, "[%s] ", timestr);
    vfprintf(log_fp, fmt, ap);
    fprintf(log_fp, "\r\n");
    fflush(log_fp);
    va_end(ap);
}

int hexchar_to_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

bool hex_to_bytes(const char *hex_str, uint8_t **out_bin, size_t *out_len) {
    size_t hex_len = strlen(hex_str);
    size_t clean_len = 0;
    for(size_t i=0; i<hex_len; i++) { 
        if(hexchar_to_val(hex_str[i]) >= 0) 
        clean_len++; 
    }
    if (clean_len % 2 != 0 || clean_len == 0) return false;
    size_t bin_len = clean_len / 2;
    uint8_t *bin = malloc(bin_len);
    if (!bin) return false;
    size_t j = 0; int high = -1;
    for(size_t i=0; i<hex_len; i++){
        int v = hexchar_to_val(hex_str[i]);
        if(v < 0) continue;
        if(high == -1) high = v;
        else { bin[j++] = (high << 4) | v; high = -1; }
    }
    *out_bin = bin; *out_len = bin_len;
    return true;
}

// 将 GSM 7-bit 压缩编码解码为标准 UTF-8/ASCII 字符串
bool gsm7bit_to_utf8(const uint8_t *src, size_t bit7_char_count, char *dst, size_t dst_max_len, size_t shift_bits) {
    if (bit7_char_count == 0 || dst_max_len == 0) return false;
    if (bit7_char_count >= dst_max_len) bit7_char_count = dst_max_len - 1;

    WriteLog("[GSM7 decode] Character count: %zu, initial shift_bits: %zu", bit7_char_count, shift_bits);
    size_t byte_idx = 0;
    size_t bit_offset = shift_bits; 

    for (size_t i = 0; i < bit7_char_count; i++) {
        byte_idx = (i * 7 + shift_bits) / 8;
        bit_offset = (i * 7 + shift_bits) % 8;

        uint8_t ch = 0;
        if (bit_offset <= 1) {
            ch = (src[byte_idx] >> bit_offset) & 0x7F;
        } else {
            uint8_t low = src[byte_idx] >> bit_offset;
            uint8_t high = src[byte_idx + 1] << (8 - bit_offset);
            ch = (low | high) & 0x7F;
        }
        dst[i] = (char)ch;
    }
    dst[bit7_char_count] = '\0';
    WriteLog("[GSM7 decode] Decoded string: %s", dst);

    return true;
}

bool ucs2be_to_utf8(const uint8_t *ucs2_src, size_t src_len, char *utf8_dst, size_t dst_max_len) {
    if (src_len % 2 != 0 || src_len == 0) {
        WriteLog("[UCS2 decode] Error: data length %zu is not a multiple of 2", src_len);
        return false;
    }
    size_t wlen = src_len / 2;
    WriteLog("[UCS2 decode] Converting %zu bytes of big-endian UCS2 to UTF-8 (wide characters: %zu)...", src_len, wlen);
    
    wchar_t *wbuf = malloc((wlen + 1) * sizeof(wchar_t));
    if (!wbuf) return false;
    for (size_t i = 0; i < wlen; i++) {
        wbuf[i] = (wchar_t)((ucs2_src[i * 2] << 8) | ucs2_src[i * 2 + 1]);
    }
    wbuf[wlen] = L'\0';
    int req_len = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)wlen, NULL, 0, NULL, NULL);
    if (req_len <= 0 || (size_t)req_len >= dst_max_len) 
    { 
        free(wbuf); 
        WriteLog("[UCS2 decode] Error: required buffer length %d overflowed", req_len);
        return false; 
    }
    WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)wlen, utf8_dst, (int)dst_max_len - 1, NULL, NULL);
    utf8_dst[req_len] = '\0'; 
    WriteLog("[UCS2 decode] Decoded text: %s", utf8_dst);
    free(wbuf);
    return true;
}

void decode_semi_octet(const uint8_t *src, size_t num_digits, char *dst) {
    size_t dst_idx = 0;
    for (size_t i = 0; dst_idx < num_digits; i++) {
        uint8_t low = src[i] & 0x0F; uint8_t high = (src[i] & 0xF0) >> 4;
        if (low < 10) dst[dst_idx++] = '0' + low;
        if (high < 10 && dst_idx < num_digits) dst[dst_idx++] = '0' + high;
    }
    dst[dst_idx] = '\0';
}

// ===================== 内存缓存核心控制逻辑 =====================
static unsigned long hash_str(const char *s) {
    unsigned long h = 5381; int c;
    while ((c = (unsigned char)*s++)) { h = ((h << 5) + h) + c; }
    return h;
}

static hash_table_t *hash_table_create(void) {
    return (hash_table_t *)calloc(1, sizeof(hash_table_t));
}

static cache_entry_t *bucket_find_entry(cache_entry_t *bucket_head, const char *tenantip) {
    cache_entry_t *e = bucket_head;
    while (e) {
        if (strcmp(e->tenantip, tenantip) == 0) return e;
        e = e->next;
    }
    return NULL;
}

static void hash_table_insert(hash_table_t *t, const char *tenantip, const char *tenantname, const char *wxid, const char *nickname) {
    unsigned long idx = hash_str(tenantip) % HASH_BUCKET_COUNT;
    cache_entry_t *e = bucket_find_entry(t->buckets[idx], tenantip);
    if (!e) {
        e = (cache_entry_t *)calloc(1, sizeof(cache_entry_t));
        snprintf(e->tenantip, sizeof(e->tenantip), "%s", tenantip);
        e->next = t->buckets[idx]; t->buckets[idx] = e;
    }
    for (wxid_node_t *n = e->wxid_list; n; n = n->next) {
        if (strcmp(n->wxid, wxid) == 0) return;
    }
    wxid_node_t *node = (wxid_node_t *)malloc(sizeof(wxid_node_t));
    snprintf(node->wxid, sizeof(node->wxid), "%s", wxid);
    snprintf(node->nickname, sizeof(node->nickname), "%s", nickname ? nickname : "");
    snprintf(node->tenantname, sizeof(node->tenantname), "%s", tenantname ? tenantname : "");
    node->next = e->wxid_list; e->wxid_list = node;
}

static cache_entry_t *hash_table_find(hash_table_t *t, const char *tenantip) {
    if (!t) return NULL;
    return bucket_find_entry(t->buckets[hash_str(tenantip) % HASH_BUCKET_COUNT], tenantip);
}

static void hash_table_free(hash_table_t *t) {
    if (!t) return;
    for (int i = 0; i < HASH_BUCKET_COUNT; i++) {
        cache_entry_t *e = t->buckets[i];
        while (e) {
            cache_entry_t *next_e = e->next; wxid_node_t *n = e->wxid_list;
            while (n) { wxid_node_t *next_n = n->next; free(n); n = next_n; }
            free(e); e = next_e;
        }
    }
    free(t);
}

static void copy_entry_to_result(cache_entry_t *e, wxid_result_t *result) {
    result->count = 0; if (!e) return;
    for (wxid_node_t *n = e->wxid_list; n && result->count < MAX_WXID_PER_QUERY; n = n->next) {
        snprintf(result->wxids[result->count], sizeof(result->wxids[0]), "%s", n->wxid);
        result->count++;
    }
}

// ===================== 数据库连接与路由数据加载 =====================
static MYSQL *db_connect(void) {
    int retry_count = 0;

    for (;;) {
        MYSQL *conn = mysql_init(NULL);
        if (!conn) {
            retry_count++;
            WriteLog("[Database] mysql_init failed; retry %d in %d seconds", retry_count, DB_RETRY_INTERVAL_MS / 1000);
        } else {
#if MYSQL_VERSION_ID >= 80000 && !defined(MARIADB_BASE_VERSION)
            enum mysql_ssl_mode ssl_mode = SSL_MODE_PREFERRED;
            int ssl_option_result = mysql_options(conn, MYSQL_OPT_SSL_MODE, &ssl_mode);
#else
            int ssl_mode = 0;
            int ssl_option_result = mysql_options(conn, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &ssl_mode);
#endif
            if (ssl_option_result != 0) {
                WriteLog("[Database] Failed to set SSL option: %s", mysql_error(conn));
                mysql_close(conn);
                return NULL;
            }
            if (mysql_real_connect(conn, g_cfg.db_host, g_cfg.db_user, g_cfg.db_password, g_cfg.db_name, DB_PORT, NULL, 0)) {
                mysql_set_character_set(conn, "utf8mb4");
                if (retry_count > 0) {
                    WriteLog("[Database] Connection restored after retry %d, host: %s", retry_count, g_cfg.db_host);
                }
                return conn;
            }

            retry_count++;
            WriteLog("[Database] Connection failed, host: %s, error: %s", g_cfg.db_host, mysql_error(conn));
            WriteLog("[Database] Retry %d in %d seconds", retry_count, DB_RETRY_INTERVAL_MS / 1000);
            mysql_close(conn);
        }

        if (g_hStopEvent && WaitForSingleObject(g_hStopEvent, DB_RETRY_INTERVAL_MS) == WAIT_OBJECT_0) {
            WriteLog("[Database] Service stop requested; cancelling reconnection");
            return NULL;
        }
        if (!g_hStopEvent) {
            Sleep(DB_RETRY_INTERVAL_MS);
        }
    }
}

static bool is_mysql_connection_error(unsigned int err_code) {
    return err_code == 2002 ||  // CR_CONNECTION_ERROR
           err_code == 2003 ||  // CR_CONN_HOST_ERROR
           err_code == 2006 ||  // CR_SERVER_GONE_ERROR
           err_code == 2013 ||  // CR_SERVER_LOST
           err_code == 2055;    // CR_SERVER_LOST_EXTENDED
}

static int db_query_with_reconnect(MYSQL **conn_ref, const char *sql, const char *log_tag) {
    if (!conn_ref || !sql || !log_tag) return -1;

    int retry_count = 0;
    for (;;) {
        if (!*conn_ref) {
            *conn_ref = db_connect();
            if (!*conn_ref) {
                WriteLog("[%s] Database connection failed; SQL execution aborted", log_tag);
                return -1;
            }
        }

        if (mysql_query(*conn_ref, sql) == 0) {
            if (retry_count > 0) {
                WriteLog("[%s] SQL retry succeeded after reconnection", log_tag);
            }
            return 0;
        }

        unsigned int err_code = mysql_errno(*conn_ref);
        const char *err_msg = mysql_error(*conn_ref);
        if (!is_mysql_connection_error(err_code) || retry_count >= DB_QUERY_RETRY_MAX) {
            WriteLog("[%s] SQL execution failed, code=%u, error=%s", log_tag, err_code, err_msg);
            return -1;
        }

        WriteLog("[%s] SQL connection lost, code=%u; reconnecting and retrying", log_tag, err_code);
        mysql_close(*conn_ref);
        *conn_ref = NULL;
        retry_count++;
    }
}

static int insert_decoded_sms_with_reconnect(MYSQL **conn_ref,
                                             const char *sender,
                                             uint16_t ref_num,
                                             bool is_16bit,
                                             const char *content_utf8,
                                             const char *target_wxid,
                                             int initial_send_status) {
    if (!conn_ref || !sender || !content_utf8 || !target_wxid) return -1;

    int retry_count = 0;
    for (;;) {
        if (!*conn_ref) {
            *conn_ref = db_connect();
            if (!*conn_ref) {
                WriteLog("[Prepared statement] Database connection failed; decoded_sms insert aborted");
                return -1;
            }
        }

        int inserted_id = -1;
        MYSQL_STMT *stmt = mysql_stmt_init(*conn_ref);
        if (!stmt) {
            unsigned int err_code = mysql_errno(*conn_ref);
            if (is_mysql_connection_error(err_code) && retry_count < DB_QUERY_RETRY_MAX) {
                WriteLog("[Prepared statement] Connection lost during mysql_stmt_init; reconnecting and retrying");
                mysql_close(*conn_ref);
                *conn_ref = NULL;
                retry_count++;
                continue;
            }
            WriteLog("[Prepared statement] mysql_stmt_init failed, code=%u, error=%s", err_code, mysql_error(*conn_ref));
            return -1;
        }

        const char *sql = "INSERT INTO decoded_sms (sender, ref_num, is_16bit, message_content, target_wxid, send_status) VALUES (?, ?, ?, ?, ?, ?);";
        if (mysql_stmt_prepare(stmt, sql, strlen(sql)) != 0) {
            unsigned int err_code = mysql_stmt_errno(stmt);
            const char *err_msg = mysql_stmt_error(stmt);
            mysql_stmt_close(stmt);

            if (is_mysql_connection_error(err_code) && retry_count < DB_QUERY_RETRY_MAX) {
                WriteLog("[Prepared statement] Connection lost during prepare, code=%u; reconnecting and retrying", err_code);
                mysql_close(*conn_ref);
                *conn_ref = NULL;
                retry_count++;
                continue;
            }

            WriteLog("[Prepared statement] decoded_sms insert failed, code=%u, error=%s", err_code, err_msg);
            return -1;
        }

        MYSQL_BIND bind[6];
        memset(bind, 0, sizeof(bind));
        unsigned long sender_len = strlen(sender);
        unsigned long content_len = strlen(content_utf8);
        unsigned long wxid_len = strlen(target_wxid);
        int is_16bit_int = is_16bit ? 1 : 0;
        int send_status_int = initial_send_status;

        bind[0].buffer_type = MYSQL_TYPE_STRING;
        bind[0].buffer = (char*)sender;
        bind[0].buffer_length = sender_len;
        bind[1].buffer_type = MYSQL_TYPE_SHORT;
        bind[1].buffer = &ref_num;
        bind[2].buffer_type = MYSQL_TYPE_TINY;
        bind[2].buffer = &is_16bit_int;
        bind[3].buffer_type = MYSQL_TYPE_STRING;
        bind[3].buffer = (char*)content_utf8;
        bind[3].buffer_length = content_len;
        bind[4].buffer_type = MYSQL_TYPE_STRING;
        bind[4].buffer = (char*)target_wxid;
        bind[4].buffer_length = wxid_len;
        bind[5].buffer_type = MYSQL_TYPE_LONG;
        bind[5].buffer = &send_status_int;
        bind[5].buffer_length = sizeof(send_status_int);

        mysql_stmt_bind_param(stmt, bind);
        if (mysql_stmt_execute(stmt) == 0) {
            inserted_id = (int)mysql_insert_id(*conn_ref);
            mysql_stmt_close(stmt);
            if (retry_count > 0) {
                WriteLog("[Prepared statement] decoded_sms insert succeeded after reconnection");
            }
            return inserted_id;
        }

        unsigned int err_code = mysql_stmt_errno(stmt);
        const char *err_msg = mysql_stmt_error(stmt);
        mysql_stmt_close(stmt);

        if (is_mysql_connection_error(err_code) && retry_count < DB_QUERY_RETRY_MAX) {
            WriteLog("[Prepared statement] Connection lost during execute, code=%u; reconnecting and retrying", err_code);
            mysql_close(*conn_ref);
            *conn_ref = NULL;
            retry_count++;
            continue;
        }

        WriteLog("[Prepared statement] decoded_sms insert failed, code=%u, error=%s", err_code, err_msg);
        return -1;
    }
}

static int cache_full_refresh(void) {
    WriteLog("[Route cache] Loading/refreshing all routing rules...");
    MYSQL *conn = db_connect();
    if (!conn) {
        WriteLog("[Route cache] Refresh aborted: database unavailable; retaining previous cache");
        return -1;
    }
    const char *sql = "SELECT t.tenantname, t.tenantip, c.wxid, c.nickname "
                      "FROM zbxalerts.paas_cluster_tenantname_ip t "
                      "JOIN zbxalerts.wechat_chatroom c ON t.tenantname = c.tenantname";
    if (db_query_with_reconnect(&conn, sql, "Route cache") != 0) {
        mysql_close(conn); return -1; 
    }
    MYSQL_RES *res = mysql_store_result(conn);
    if (!res) { mysql_close(conn); return -1; }

    hash_table_t *new_table = hash_table_create();
    MYSQL_ROW row;
    int count = 0;
    while ((row = mysql_fetch_row(res)) != NULL) {
        if (row[1] && row[2] && row[1][0] != '\0' && row[2][0] != '\0') {
            hash_table_insert(new_table, row[1], row[0], row[2], row[3]);
            count++;
        }
    }
    mysql_free_result(res); mysql_close(conn);

    pthread_rwlock_wrlock(&g_cache_lock);
    hash_table_t *old_table = g_cache; g_cache = new_table;
    pthread_rwlock_unlock(&g_cache_lock);
    hash_table_free(old_table);
    
    WriteLog("[Route cache] Refresh complete; loaded %d mappings", count);
    return 0;
}

static int query_db_by_ip(const char *tenantip, wxid_result_t *result) {
    result->count = 0;
    WriteLog("[Route lookup] Cache miss; querying database for IP: %s", tenantip);
    MYSQL *conn = db_connect();
    if (!conn) return -1;
    char sql[512], escaped_ip[256];
    mysql_real_escape_string(conn, escaped_ip, tenantip, strlen(tenantip));
    snprintf(sql, sizeof(sql),
        "SELECT t.tenantname, t.tenantip, c.wxid, c.nickname "
        "FROM zbxalerts.paas_cluster_tenantname_ip t "
        "JOIN zbxalerts.wechat_chatroom c ON t.tenantname = c.tenantname "
        "WHERE t.tenantip = '%s'", escaped_ip);

    if (db_query_with_reconnect(&conn, sql, "Route lookup") != 0) { mysql_close(conn); return -1; }
    MYSQL_RES *res = mysql_store_result(conn);
    if (!res) { mysql_close(conn); return -1; }
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res)) != NULL) {
        if (!row[2] || row[2][0] == '\0') continue;
        if (result->count < MAX_WXID_PER_QUERY) {
            snprintf(result->wxids[result->count], sizeof(result->wxids[0]), "%s", row[2]);
            result->count++;
        }
        pthread_rwlock_wrlock(&g_cache_lock);
        if (g_cache) hash_table_insert(g_cache, row[1], row[0], row[2], row[3]);
        pthread_rwlock_unlock(&g_cache_lock);
    }
    mysql_free_result(res); mysql_close(conn);
    WriteLog("[Route lookup] Database query complete; IP: %s maps to %d groups", tenantip, result->count);
    return result->count > 0 ? 0 : -1;
}

static int lookup_wxid_by_tenantip(const char *tenantip, wxid_result_t *result) {
    result->count = 0;
    pthread_rwlock_rdlock(&g_cache_lock);
    cache_entry_t *e = hash_table_find(g_cache, tenantip);
    if (e) copy_entry_to_result(e, result);
    pthread_rwlock_unlock(&g_cache_lock);
    
    if (result->count > 0) {
        WriteLog("[Route lookup] Cache hit; IP: %s maps to %d WeChat groups", tenantip, result->count);
        return 0;
    }
    return query_db_by_ip(tenantip, result);
}

DWORD WINAPI CacheRefreshThreadProc(LPVOID lpParam) {
    (void)lpParam;
    WriteLog("[Background thread] Periodic full route refresh thread started");
    for (;;) {
        DWORD wait_ms = (DWORD)g_cfg.cache_refresh_interval_sec * 1000;
        if (g_hStopEvent &&
            WaitForSingleObject(g_hStopEvent, wait_ms) == WAIT_OBJECT_0) {
            break;
        }
        if (!g_hStopEvent) Sleep(wait_ms);
        cache_full_refresh();
    }
    WriteLog("[Background thread] Route cache refresh thread stopped");
    return 0;
}

// ===================== 从短信文本中提取 IP =====================
static int extract_tenantip_from_message(const char *msg, char *out_ip, size_t out_len) {
    if (sms_extract_tenantip(msg, out_ip, out_len) == 0) {
        WriteLog("[IP extraction] Matched target IP in SMS: %s", out_ip);
        return 0;
    }
    return -1;
}

// ===================== JSON 字符串转义函数 =====================
static void json_escape_string(const char *src, char *dst, size_t dst_size) {
    size_t dst_idx = 0;
    for (size_t i = 0; src[i] != '\0' && dst_idx < dst_size - 2; i++) {
        switch (src[i]) {
            case '\\': dst[dst_idx++] = '\\'; dst[dst_idx++] = '\\'; break;
            case '"':  dst[dst_idx++] = '\\'; dst[dst_idx++] = '"'; break;
            case '\n': dst[dst_idx++] = '\\'; dst[dst_idx++] = 'n'; break;
            case '\r': dst[dst_idx++] = '\\'; dst[dst_idx++] = 'r'; break;
            case '\t': dst[dst_idx++] = '\\'; dst[dst_idx++] = 't'; break;
            default:   dst[dst_idx++] = src[i]; break;
        }
    }
    dst[dst_idx] = '\0';
}

// ===================== 微信接口发送驱动 (带5秒超时) =====================
static size_t curl_write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    size_t real_size = size * nmemb; 
    ResponseData *resp = (ResponseData *)userp;
    char *new_buf = realloc(resp->buffer, resp->len + real_size + 1);
    if (!new_buf) return 0;
    resp->buffer = new_buf; 
    memcpy(resp->buffer + resp->len, contents, real_size);
    resp->len += real_size; 
    resp->buffer[resp->len] = '\0';
    return real_size;
}

static int send_wechat_message(const char *wxid, const char *content) {
    CURL *curl = curl_easy_init();
    if (!curl || !content) return -1;

    char new_content[4096]; 
    const char *marker = strstr(content, "=>| ");
    const char *ptr_from = marker ? (marker + 4) : content;
    char *ptr_to = new_content;

    if (!marker) {
        WriteLog("[Content cleanup] Missing '=>| ' marker; message not sent, original content: %s", content);
        curl_easy_cleanup(curl);
		return -2;
    }

    while(*ptr_from != '\0' && ptr_to < new_content + sizeof(new_content) - 1) {
        if(*ptr_from == '\r' && *(ptr_from + 1) == '\n') {
            *ptr_to = '\n';
            ptr_to++;
            ptr_from += 2;
        } else if(*ptr_from == '|' && *(ptr_from + 1) == ' ') {
            ptr_from += 2;
        } else { 
            *ptr_to = *ptr_from; 
            ptr_to++; 
            ptr_from++;
        }
    }
    *ptr_to = '\0';

    char escaped_content[8192];
    json_escape_string(new_content, escaped_content, sizeof(escaped_content));

    char body[8192];
    snprintf(body, sizeof(body), "{\"wxid\":\"%s\",\"content\":\"%s\"}", wxid, escaped_content);
    WriteLog("msg to go: %s\n", body);
	
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    ResponseData resp_data = { malloc(RESP_BUF_INIT_SIZE), 0 };
    if (!resp_data.buffer) { 
        curl_slist_free_all(headers); 
        curl_easy_cleanup(curl); 
        return -1; 
    }
    resp_data.buffer[0] = '\0';
    
    curl_easy_setopt(curl, CURLOPT_URL, g_cfg.wechat_send_api_url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_data);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L); 

    WriteLog("[HTTP client] Sending payload to WeChat group %s...", wxid);
    CURLcode rc = curl_easy_perform(curl);
    long http_code = 0; 
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(headers); 
    curl_easy_cleanup(curl);

    int ret_status = -1;
    if (rc == CURLE_OK && http_code >= 200 && http_code < 300) {
        if (strstr(resp_data.buffer, "\"msg\":\"success\"") != NULL) {
            ret_status = 0;
        } else {
            WriteLog("[HTTP error] Gateway response did not contain success flag. Body: %s", resp_data.buffer);
        }
    } else {
        WriteLog("[HTTP error] CURL code: %d, HTTP status: %ld", rc, http_code);
    }
    free(resp_data.buffer); return ret_status;
}

static int post_json_request(const char *url, const char *body, int timeout_sec,
                             ResponseData *response) {
    CURL *curl = curl_easy_init();
    if (!curl || !url || !body || !response) return -1;

    response->buffer = malloc(RESP_BUF_INIT_SIZE);
    response->len = 0;
    if (!response->buffer) {
        curl_easy_cleanup(curl);
        return -1;
    }
    response->buffer[0] = '\0';

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json; charset=utf-8");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, response);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)timeout_sec);

    CURLcode rc = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK || http_code < 200 || http_code >= 300) {
        WriteLog("[Command HTTP] Request failed CURL=%d HTTP=%ld URL=%s",
                 (int)rc, http_code, url);
        free(response->buffer);
        response->buffer = NULL;
        response->len = 0;
        return -1;
    }
    return 0;
}

static int json_string_value(const char *json, const char *key,
                             char *output, size_t output_size) {
    jsmn_parser parser;
    jsmntok_t tokens[128];
    if (!json || !key || !output || output_size == 0) return -1;

    jsmn_init(&parser);
    int token_count = jsmn_parse(&parser, json, strlen(json), tokens,
                                 sizeof(tokens) / sizeof(tokens[0]));
    if (token_count < 2) return -1;

    size_t key_length = strlen(key);
    for (int i = 1; i + 1 < token_count; i++) {
        jsmntok_t *candidate = &tokens[i];
        if (candidate->type != JSMN_STRING ||
            (size_t)(candidate->end - candidate->start) != key_length ||
            strncmp(json + candidate->start, key, key_length) != 0) {
            continue;
        }
        jsmntok_t *value = &tokens[i + 1];
        if (value->type != JSMN_STRING) return -1;
        size_t length = (size_t)(value->end - value->start);
        if (length >= output_size) return -1;
        memcpy(output, json + value->start, length);
        output[length] = '\0';
        return 0;
    }
    return -1;
}

static int lookup_chatroom_wxid(const char *nickname, char *wxid, size_t wxid_size) {
    char literal_nickname[SMS_ROUTE_NICKNAME_MAX * 2 + 1];
    size_t literal_length = 0;
    for (const unsigned char *source = (const unsigned char *)nickname;
         *source != '\0' && literal_length + 2 < sizeof(literal_nickname);
         source++) {
        if (*source == '\'' || *source == '\\') {
            literal_nickname[literal_length++] = *source == '\'' ? '\'' : '\\';
            literal_nickname[literal_length++] = (char)*source;
        } else {
            literal_nickname[literal_length++] = (char)*source;
        }
    }
    literal_nickname[literal_length] = '\0';

    char nickname_hex[SMS_ROUTE_NICKNAME_MAX * 2 + 1];
    const unsigned char *bytes = (const unsigned char *)nickname;
    for (size_t i = 0; i < strlen(nickname); i++) {
        snprintf(nickname_hex + i * 2, 3, "%02X", bytes[i]);
    }
    nickname_hex[strlen(nickname) * 2] = '\0';

    const char *sql_patterns[] = {
        "SELECT UserName AS wxid, NickName FROM Contact "
        "WHERE Type=2 AND hex(NickName)='%s' LIMIT 1",
        "SELECT UserName AS wxid, NickName FROM Contact "
        "WHERE Type=2 AND NickName='%s' LIMIT 1"
    };
    const char *sql_values[] = {nickname_hex, literal_nickname};

    int result = -1;
    for (size_t strategy = 0; strategy < 2 && result != 0; strategy++) {
        char sql[sizeof(literal_nickname) + 256];
        snprintf(sql, sizeof(sql), sql_patterns[strategy], sql_values[strategy]);

        char escaped_sql[sizeof(sql) * 2 + 1];
        json_escape_string(sql, escaped_sql, sizeof(escaped_sql));
        char body[sizeof(escaped_sql) + 128];
        snprintf(body, sizeof(body),
                 "{\"dbName\":\"MicroMsg.db\",\"sql\":\"%s\"}", escaped_sql);

        ResponseData response = {0};
        if (post_json_request(g_cfg.wechat_exec_sql_url, body,
                              g_cfg.command_http_timeout_sec, &response) != 0) {
            continue;
        }

        char success[32] = {0};
        result = json_string_value(response.buffer, "msg", success, sizeof(success));
        if (result != 0 || strcmp(success, "success") != 0 ||
            json_string_value(response.buffer, "wxid", wxid, wxid_size) != 0) {
            WriteLog("[Command routing] Lookup strategy %d found no match: %s",
                     strategy == 0 ? 1 : 2, response.buffer);
            result = -1;
        } else {
            WriteLog("[Command routing] WeChat group found strategy=%s nickname=%s wxid=%s",
                     strategy == 0 ? "hex_exact" : "literal_exact",
                     nickname, wxid);
        }
        free(response.buffer);
    }

    if (result != 0) {
        char compact_raw[SMS_ROUTE_NICKNAME_MAX];
        size_t compact_length = 0;
        for (const unsigned char *source = (const unsigned char *)nickname;
             *source != '\0' && compact_length + 1 < sizeof(compact_raw);
             source++) {
            if (!isspace(*source)) {
                compact_raw[compact_length++] = (char)*source;
            }
        }
        compact_raw[compact_length] = '\0';

        char compact_nickname[sizeof(compact_raw) * 2 + 1];
        size_t escaped_length = 0;
        for (const unsigned char *source = (const unsigned char *)compact_raw;
             *source != '\0' &&
             escaped_length + 2 < sizeof(compact_nickname);
             source++) {
            if (*source == '\'' || *source == '\\') {
                compact_nickname[escaped_length++] =
                    *source == '\'' ? '\'' : '\\';
            }
            compact_nickname[escaped_length++] = (char)*source;
        }
        compact_nickname[escaped_length] = '\0';

        char sql[sizeof(compact_nickname) + 300];
        snprintf(sql, sizeof(sql),
                 "SELECT UserName AS wxid, NickName, hex(NickName) AS nickname_hex, "
                 "length(NickName) AS nickname_len FROM Contact WHERE Type=2 "
                 "AND replace(NickName, ' ', '') LIKE '%%%s%%' LIMIT 10",
                 compact_nickname);
        char escaped_sql[sizeof(sql) * 2 + 1];
        json_escape_string(sql, escaped_sql, sizeof(escaped_sql));
        char body[sizeof(escaped_sql) + 128];
        snprintf(body, sizeof(body),
                 "{\"dbName\":\"MicroMsg.db\",\"sql\":\"%s\"}", escaped_sql);
        ResponseData diagnostics = {0};
        if (post_json_request(g_cfg.wechat_exec_sql_url, body,
                              g_cfg.command_http_timeout_sec, &diagnostics) == 0) {
            WriteLog("[Command routing] Whitespace-insensitive candidate diagnostics: %s", diagnostics.buffer);
            free(diagnostics.buffer);
        }
    }
    return result;
}

static int send_wechat_plain_message(const char *wxid, const char *content) {
    char escaped_wxid[300];
    char escaped_content[COMMAND_CONFIRMATION_SIZE];
    json_escape_string(wxid, escaped_wxid, sizeof(escaped_wxid));
    json_escape_string(content, escaped_content, sizeof(escaped_content));

    char body[8192];
    snprintf(body, sizeof(body),
             "{\"wxid\":\"%s\",\"content\":\"%s\"}",
             escaped_wxid, escaped_content);

    ResponseData response = {0};
    int result = post_json_request(g_cfg.wechat_send_api_url, body,
                                   g_cfg.command_http_timeout_sec, &response);
    if (result == 0) {
        char message[32] = {0};
        if (json_string_value(response.buffer, "msg", message, sizeof(message)) != 0 ||
            strcmp(message, "success") != 0) {
            WriteLog("[Command HTTP] WeChat API did not return success: %s", response.buffer);
            result = -1;
        }
        free(response.buffer);
    }
    return result;
}

static int mysql_execute_prepared(MYSQL *conn, const char *sql,
                                 MYSQL_BIND *params, unsigned int param_count) {
    MYSQL_STMT *stmt = mysql_stmt_init(conn);
    if (!stmt) return -1;
    int result = -1;

    if (mysql_stmt_prepare(stmt, sql, strlen(sql)) == 0 &&
        mysql_stmt_bind_param(stmt, params) == 0 &&
        mysql_stmt_execute(stmt) == 0) {
        result = 0;
    } else {
        WriteLog("[Command database] Prepared statement execution failed, error=%s", mysql_stmt_error(stmt));
    }
    (void)param_count;
    mysql_stmt_close(stmt);
    return result;
}

static void mysql_string_bind(MYSQL_BIND *bind, char *value) {
    memset(bind, 0, sizeof(*bind));
    bind->buffer_type = MYSQL_TYPE_STRING;
    bind->buffer = value;
    bind->buffer_length = (unsigned long)strlen(value);
}

static int lookup_single_string_by_param(MYSQL *conn, const char *sql,
                                         const char *param,
                                         char *output, size_t output_size) {
    MYSQL_STMT *stmt = mysql_stmt_init(conn);
    MYSQL_BIND params[1];
    MYSQL_BIND results[1];
    unsigned long result_length = 0;

    mysql_string_bind(&params[0], (char *)param);
    if (!stmt || mysql_stmt_prepare(stmt, sql, strlen(sql)) != 0 ||
        mysql_stmt_bind_param(stmt, params) != 0) {
        if (stmt) {
            WriteLog("[Command database] Single-value query preparation failed, error=%s", mysql_stmt_error(stmt));
            mysql_stmt_close(stmt);
        }
        return -1;
    }

    memset(results, 0, sizeof(results));
    results[0].buffer_type = MYSQL_TYPE_STRING;
    results[0].buffer = output;
    results[0].buffer_length = (unsigned long)output_size - 1;
    results[0].length = &result_length;

    int result = -1;
    if (mysql_stmt_execute(stmt) == 0 &&
        mysql_stmt_bind_result(stmt, results) == 0 &&
        mysql_stmt_store_result(stmt) == 0 &&
        mysql_stmt_fetch(stmt) == 0) {
        size_t length = result_length < output_size - 1 ? result_length : output_size - 1;
        output[length] = '\0';
        result = 0;
    } else {
        WriteLog("[Command database] Single-value query returned no data");
    }
    mysql_stmt_close(stmt);
    return result;
}

static int lookup_local_chatroom_wxid(MYSQL *conn, const char *nickname,
                                      char *wxid, size_t wxid_size) {
    const char *sql =
        "SELECT wxid FROM zbxalerts.wechat_chatroom "
        "WHERE nickname=? LIMIT 1";
    return lookup_single_string_by_param(conn, sql, nickname, wxid, wxid_size);
}

static int upsert_chatroom(MYSQL *conn, const char *wxid, const char *nickname) {
    char mutable_wxid[128];
    char mutable_nickname[SMS_ROUTE_NICKNAME_MAX];
    char mutable_type[256];
    char old_tenant[128] = {0};
    const char *select_tenant =
        "SELECT tenantname FROM zbxalerts.wechat_chatroom "
        "WHERE wxid=? LIMIT 1";
    int had_old_tenant =
        lookup_single_string_by_param(conn, select_tenant, wxid,
                                      old_tenant, sizeof(old_tenant)) == 0;
    snprintf(mutable_wxid, sizeof(mutable_wxid), "%s", wxid);
    snprintf(mutable_nickname, sizeof(mutable_nickname), "%s", nickname);
    snprintf(mutable_type, sizeof(mutable_type), "%s", g_cfg.chatroom_type);

    MYSQL_BIND params[4];
    mysql_string_bind(&params[0], mutable_wxid);
    mysql_string_bind(&params[1], mutable_nickname);
    mysql_string_bind(&params[2], mutable_type);
    mysql_string_bind(&params[3], mutable_wxid);

    const char *upsert =
        "INSERT INTO zbxalerts.wechat_chatroom "
        "(wxid,nickname,chatroom_type,tenantname) VALUES (?,?,?,?) "
        "ON DUPLICATE KEY UPDATE nickname=VALUES(nickname),"
        "chatroom_type=VALUES(chatroom_type),tenantname=VALUES(tenantname),"
        "update_time=CURRENT_TIMESTAMP";
    if (mysql_execute_prepared(conn, upsert, params, 4) != 0) return -1;

    if (had_old_tenant && strcmp(old_tenant, wxid) != 0) {
        char new_tenant[128];
        snprintf(new_tenant, sizeof(new_tenant), "%s", wxid);
        MYSQL_BIND sync_params[2];
        mysql_string_bind(&sync_params[0], new_tenant);
        mysql_string_bind(&sync_params[1], old_tenant);
        const char *sync_sql =
            "UPDATE zbxalerts.paas_cluster_tenantname_ip "
            "SET tenantname=? WHERE tenantname=?";
        if (mysql_execute_prepared(conn, sync_sql, sync_params, 2) != 0) return -1;
        WriteLog("[Command routing] Synchronized tenantname %s -> %s", old_tenant, wxid);
    }
    return 0;
}

static int insert_tenant_ips(MYSQL *conn, const char *wxid,
                             const struct sms_route_command *command) {
    const char *sql =
        "INSERT INTO zbxalerts.paas_cluster_tenantname_ip "
        "(tenantname,clustername,tenantip) VALUES (?,?,?)";
    for (size_t i = 0; i < command->ip_count; i++) {
        char tenant[128];
        char ip[SMS_ROUTE_IP_TEXT_MAX];
        MYSQL_BIND params[3];
        snprintf(tenant, sizeof(tenant), "%s", wxid);
        snprintf(ip, sizeof(ip), "%s", command->ips[i]);
        mysql_string_bind(&params[0], tenant);
        mysql_string_bind(&params[1], tenant);
        mysql_string_bind(&params[2], ip);
        if (mysql_execute_prepared(conn, sql, params, 3) != 0) return -1;
    }
    return 0;
}

static int update_decoded_sms_status(MYSQL *conn, int row_id, int status) {
    const char *sql =
        "UPDATE zbxalerts.decoded_sms SET send_status=? WHERE id=?";
    MYSQL_BIND params[2];
    memset(params, 0, sizeof(params));
    params[0].buffer_type = MYSQL_TYPE_LONG;
    params[0].buffer = &status;
    params[0].is_unsigned = 0;
    params[1].buffer_type = MYSQL_TYPE_LONG;
    params[1].buffer = &row_id;
    params[1].is_unsigned = 0;
    return mysql_execute_prepared(conn, sql, params, 2);
}

static int process_command_row(MYSQL *conn, int row_id,
                               const char *sender, const char *message) {
    struct sms_route_command command;
    enum sms_route_command_type command_type =
        sms_route_command_parse(message, &command);

    const char *claim_sql =
        "UPDATE zbxalerts.decoded_sms SET send_status=-10 "
        "WHERE id=? AND send_status=0";
    MYSQL_STMT *claim_stmt = mysql_stmt_init(conn);
    MYSQL_BIND claim_params[1];
    memset(claim_params, 0, sizeof(claim_params));
    claim_params[0].buffer_type = MYSQL_TYPE_LONG;
    claim_params[0].buffer = &row_id;
    if (!claim_stmt ||
        mysql_stmt_prepare(claim_stmt, claim_sql, strlen(claim_sql)) != 0 ||
        mysql_stmt_bind_param(claim_stmt, claim_params) != 0 ||
        mysql_stmt_execute(claim_stmt) != 0 ||
        mysql_stmt_affected_rows(claim_stmt) != 1) {
        if (claim_stmt) mysql_stmt_close(claim_stmt);
        return 1;
    }
    mysql_stmt_close(claim_stmt);

    if (command_type == SMS_ROUTE_COMMAND_NONE) {
        return update_decoded_sms_status(conn, row_id, -3);
    }
    if (command_type == SMS_ROUTE_COMMAND_INVALID ||
        !sms_route_sender_allowed(sender, g_cfg.allowed_senders)) {
        return update_decoded_sms_status(conn, row_id, -1);
    }

    char wxid[128] = {0};
    if (command_type == SMS_ROUTE_COMMAND_ROUTE) {
        if (lookup_chatroom_wxid(command.nickname, wxid, sizeof(wxid)) != 0) {
            update_decoded_sms_status(conn, row_id, -1);
            return -1;
        }
    } else if (lookup_local_chatroom_wxid(conn, command.nickname,
                                           wxid, sizeof(wxid)) != 0) {
        update_decoded_sms_status(conn, row_id, -1);
        return -1;
    }

    if (mysql_autocommit(conn, 0) != 0) {
        WriteLog("[Command processing] Failed to start transaction row_id=%d error=%s",
                 row_id, mysql_error(conn));
        update_decoded_sms_status(conn, row_id, -1);
        return -1;
    }
    int operation_result = command_type == SMS_ROUTE_COMMAND_ROUTE
        ? upsert_chatroom(conn, wxid, command.nickname)
        : insert_tenant_ips(conn, wxid, &command);

    char confirmation[COMMAND_CONFIRMATION_SIZE];
    if (operation_result == 0) {
        if (command_type == SMS_ROUTE_COMMAND_ROUTE) {
            snprintf(confirmation, sizeof(confirmation),
                     "Route to this group built. Group wxid is %s", wxid);
        } else {
            size_t used = (size_t)snprintf(
                confirmation, sizeof(confirmation),
                "_smsRegister succeeded. inserted %zu IPs: ",
                command.ip_count);
            for (size_t i = 0; i < command.ip_count && used < sizeof(confirmation); i++) {
                int written = snprintf(
                    confirmation + used, sizeof(confirmation) - used,
                    i == 0 ? "%s" : ", %s", command.ips[i]);
                if (written < 0) break;
                size_t step = (size_t)written;
                if (step >= sizeof(confirmation) - used) {
                    used = sizeof(confirmation) - 1;
                    break;
                }
                used += step;
            }
        }
        operation_result = send_wechat_plain_message(wxid, confirmation);
    }

    if (operation_result == 0 &&
        update_decoded_sms_status(conn, row_id, 1) == 0) {
        if (mysql_commit(conn) == 0) {
            mysql_autocommit(conn, 1);
            WriteLog("[Command processing] Succeeded row_id=%d type=%d nickname=%s",
                     row_id, command_type, command.nickname);
            return 0;
        }
        WriteLog("[Command processing] Commit failed row_id=%d error=%s",
                 row_id, mysql_error(conn));
    }

    mysql_rollback(conn);
    mysql_autocommit(conn, 1);
    update_decoded_sms_status(conn, row_id, -1);
    WriteLog("[Command processing] Failed row_id=%d type=%d nickname=%s",
             row_id, command_type, command.nickname);
    return -1;
}

// ===================== 核心分发：纯异步落库 =====================
void dispatch_decoded_sms(const char *sender, uint16_t ref_num, bool is_16bit, const char *content_utf8, int initial_send_status) {
    char ip[64];
    wxid_result_t route_result;
    route_result.count = 0;

    WriteLog("[Message routing] Processing decoded message...");
    if (extract_tenantip_from_message(content_utf8, ip, sizeof(ip)) != 0) {
        WriteLog("[Message routing] Warning: no valid closing <IP> marker; using fallback WeChat group: %s", g_cfg.fallback_wxid);
        strcpy(route_result.wxids[0], g_cfg.fallback_wxid); route_result.count = 1;
    } else {
        if (lookup_wxid_by_tenantip(ip, &route_result) != 0 || route_result.count == 0) {
            WriteLog("[Message routing] Warning: no mapping for IP %s; using fallback group", ip);
            strcpy(route_result.wxids[0], g_cfg.fallback_wxid); route_result.count = 1;
        }
    }

    for (int i = 0; i < route_result.count; i++) {
        int inserted_id = insert_decoded_sms_with_reconnect(&mysql,
                                                            sender,
                                                            ref_num,
                                                            is_16bit,
                                                            content_utf8,
                                                            route_result.wxids[i],
                                                            initial_send_status);

        if (inserted_id != -1) {
            WriteLog("[Database insert] Decoded message stored (row ID: %d) -> target group: %s", inserted_id, route_result.wxids[i]);
        }
    }
}

static int build_allowed_sender_filter(MYSQL *conn, char *output, size_t output_size) {
    if (!conn || !output || output_size == 0 || g_cfg.allowed_senders[0] == '\0') {
        return -1;
    }

    char configured[sizeof(g_cfg.allowed_senders)];
    snprintf(configured, sizeof(configured), "%s", g_cfg.allowed_senders);
    size_t used = 0;
    char *entry = configured;

    while (entry != NULL) {
        char *separator = strchr(entry, ',');
        if (separator) *separator = '\0';

        char *value = entry;
        while (isspace((unsigned char)*value)) value++;
        size_t value_length = strlen(value);
        while (value_length > 0 && isspace((unsigned char)value[value_length - 1])) {
            value[--value_length] = '\0';
        }

        if (value_length > 0) {
            char escaped[2048];
            mysql_real_escape_string(conn, escaped, value, value_length);
            int written = snprintf(output + used, output_size - used,
                                   used == 0 ? "'%s'" : ",'%s'", escaped);
            if (written < 0 || (size_t)written >= output_size - used) return -1;
            used += (size_t)written;
        }

        if (!separator) break;
        entry = separator + 1;
    }
    return used > 0 ? 0 : -1;
}

void* SmsCommandWorkerThreadProc(void* lpParam) {
    (void)lpParam;

    if (g_cfg.allowed_senders[0] == '\0') {
        WriteLog("[Command processing] ALLOWED_SENDERS is not configured; SMS commands disabled");
        return NULL;
    }

    WriteLog("[Command processing] Background thread started interval=%d batch=%d",
             g_cfg.command_interval_sec, g_cfg.command_batch_size);
    while (!(g_hStopEvent &&
             WaitForSingleObject(g_hStopEvent, 0) == WAIT_OBJECT_0)) {
        MYSQL *conn = db_connect();
        if (!conn) {
            Sleep(2000);
            continue;
        }

        char sender_filter[4096] = {0};
        if (build_allowed_sender_filter(conn, sender_filter, sizeof(sender_filter)) != 0) {
            WriteLog("[Command processing] Allowed sender configuration is empty or too long; skipping this cycle");
            mysql_close(conn);
            Sleep((DWORD)g_cfg.command_interval_sec * 1000);
            continue;
        }

        char recovery_query[8192];
        snprintf(recovery_query, sizeof(recovery_query),
                 "UPDATE zbxalerts.decoded_sms SET send_status=0 "
                 "WHERE send_status=-10 AND receive_time < DATE_SUB(NOW(), INTERVAL 10 MINUTE) "
                 "AND sender IN (%s)",
                 sender_filter);
        db_query_with_reconnect(&conn, recovery_query, "Command recovery");

        char query[8192];
        snprintf(query, sizeof(query),
                 "SELECT id,sender,message_content FROM zbxalerts.decoded_sms "
                 "WHERE send_status=0 AND sender IN (%s) "
                 "AND (LOCATE('_smsroute', LOWER(LTRIM(message_content)))=1 "
                 "OR LOCATE('_smsregister', LOWER(LTRIM(message_content)))=1) "
                 "ORDER BY id ASC LIMIT %d",
                 sender_filter, g_cfg.command_batch_size);

        if (db_query_with_reconnect(&conn, query, "Command processing") == 0) {
            MYSQL_RES *result = mysql_store_result(conn);
            if (result) {
                int success_count = 0;
                MYSQL_ROW row;
                while ((row = mysql_fetch_row(result)) != NULL) {
                    if (!row[0] || !row[1] || !row[2]) continue;
                    if (process_command_row(conn, atoi(row[0]), row[1], row[2]) == 0) {
                        success_count++;
                    }
                }
                mysql_free_result(result);
                if (success_count > 0) cache_full_refresh();
            } else {
                WriteLog("[Command processing] mysql_store_result failed: %s", mysql_error(conn));
            }
        }
        mysql_close(conn);

        DWORD wait_ms = (DWORD)g_cfg.command_interval_sec * 1000;
        if (g_hStopEvent &&
            WaitForSingleObject(g_hStopEvent, wait_ms) == WAIT_OBJECT_0) {
            break;
        }
        if (!g_hStopEvent) Sleep(wait_ms);
    }
    WriteLog("[Command processing] Background thread stopped");
    return NULL;
}

// ===================== 独立的后台异步微信发送线程 =====================
void* WeChatAsyncPushThreadProc(void* lpParam) {
    (void)lpParam;
    WriteLog("[Background thread] Asynchronous WeChat sender started");
    
    // 等待3秒让系统完全初始化
    Sleep(3000);
    WriteLog("[Background thread] Initialization wait complete; entering main loop");

    while (1) {
        if (g_hStopEvent &&
            WaitForSingleObject(g_hStopEvent, 0) == WAIT_OBJECT_0) {
            break;
        }

        MYSQL *async_mysql = db_connect();
        if (!async_mysql) {
            WriteLog("[Background thread] Database connection failed; retrying in 2 seconds");
            Sleep(2000); 
            continue;
        }

        // WriteLog("[Background thread] Scanning message queue...");
        const char *sql =
            "SELECT id, target_wxid, message_content FROM decoded_sms "
            "WHERE send_status=0 AND sender='106589665811' "
            "AND LOCATE('_smsroute', LOWER(LTRIM(message_content)))<>1 "
            "AND LOCATE('_smsregister', LOWER(LTRIM(message_content)))<>1 "
            "ORDER BY id ASC LIMIT 50;";
        if (db_query_with_reconnect(&async_mysql, sql, "Background thread") == 0) {
            MYSQL_RES *res = mysql_store_result(async_mysql);
            if (res) {
                int row_count = 0;
                MYSQL_ROW row;
                while ((row = mysql_fetch_row(res))) {
                    row_count++;
                    int id = atoi(row[0]); 
                    const char *target_wxid = row[1]; 
                    const char *content = row[2];
                    int ret_code = 0;
                    WriteLog("[Send queue] Found pending message (ID: %d), target group: %s", id, target_wxid);
                    ret_code = send_wechat_message(target_wxid, content);
                    if (ret_code == 0) {
                        WriteLog("[Send success] Target WeChat group received message (row ID: %d)", id);
                        char up_sql[128]; 
                        snprintf(up_sql, sizeof(up_sql), "UPDATE decoded_sms SET send_status=1 WHERE id=%d", id);
                        if (db_query_with_reconnect(&async_mysql, up_sql, "Background thread") != 0) {
                            WriteLog("[Background thread] Failed to update send_status, ID=%d", id);
                            break;
                        }
                    } else if (ret_code == -1) {
                        WriteLog("[Send failure] Delivery failed; retry handling triggered (ID: %d)", id);
                        break; 
                    } else if (ret_code == -2) {
                        WriteLog("[Send cancelled] Invalid message, ID: %d", id);
                        char up_sql2[128]; 
                        snprintf(up_sql2, sizeof(up_sql2), "UPDATE decoded_sms SET send_status=-2 WHERE id=%d", id);
                        if (db_query_with_reconnect(&async_mysql, up_sql2, "Background thread") != 0) {
                            WriteLog("[Background thread] Failed to update send_status, ID=%d", id);
                            break;
                        }
                    }
                }
                mysql_free_result(res);
                if (row_count == 0) {
                    ; // WriteLog("[Background thread] Queue is empty");
                }
            } else {
                WriteLog("[Background thread] mysql_store_result returned NULL");
            }
        } else {
            WriteLog("[Background thread] Database query failed");
        }
        
        mysql_close(async_mysql);
        Sleep(3000); 
    }
    
    WriteLog("[Background thread] Asynchronous WeChat sender stopped");
    return NULL;
}

// ===================== 🛠️ 深度细化的 PDU 协议解包层 =====================
bool parse_raw_pdu(const char *raw_hex, SMSFrame *frame) {
    if (!raw_hex || !frame) return false;
    memset(frame, 0, sizeof(SMSFrame)); 
    uint8_t *bin = NULL; 
    size_t bin_len = 0;
    
    WriteLog("[PDU parsing] Starting byte-level parsing of raw hexadecimal data");
    WriteLog("[PDU parsing] Raw hex string: %s", raw_hex);

    if (!hex_to_bytes(raw_hex, &bin, &bin_len)) {
        WriteLog("[PDU parsing] Error: failed to convert hexadecimal input to binary");
        return false;
    }
    WriteLog("[PDU parsing] Converted to binary, length: %zu bytes", bin_len);
    if (bin_len < 2) { free(bin); return false; }
    
    size_t pos = 0; 
    
    // 1. SCA 段解析
    uint8_t sca_len = bin[pos++];   
    WriteLog("[PDU parsing] [1/9] SMS center (SCA) length: 0x%02X (%d bytes)", sca_len, sca_len);
    if (pos + sca_len >= bin_len) { 
        WriteLog("[PDU parsing] Bounds error: SCA length exceeds packet size");
        free(bin); return false; 
    }
    if (sca_len > 0) {
        char sca_num[32] = {0};
        uint8_t sca_type = bin[pos];
        decode_semi_octet(&bin[pos + 1], (sca_len - 1) * 2, sca_num);
        WriteLog("[PDU parsing] SCA type: 0x%02X, SCA number: %s", sca_type, sca_num);
    }
    pos += sca_len; 

    // 2. PDU-Type 解析
    uint8_t first_octet = bin[pos++];  
    bool has_udh = (first_octet & 0x40) ? true : false;  
    WriteLog("[PDU parsing] [2/9] PDU-Type / First-Octet: 0x%02X (bit 6 UDH flag: %s)",
             first_octet, has_udh ? "1 [UDH present; multipart or multimedia]" : "0 [no UDH; single-part SMS]");
    if (pos >= bin_len) { free(bin); return false; }
    
    // 3. OA 发送方地址解析
    uint8_t oa_digits = bin[pos++];  
    uint8_t oa_bytes = (oa_digits + 1) / 2; 
    uint8_t oa_type = bin[pos++];
    WriteLog("[PDU parsing] [3/9] Sender (OA) length: %d digits, storage: %d bytes, OA type: 0x%02X",
             oa_digits, oa_bytes, oa_type);
    
    if (pos + oa_bytes >= bin_len) { 
        WriteLog("[PDU parsing] Bounds error: OA number exceeds packet size");
        free(bin); return false; 
    }
    
    if (oa_digits > 0 && oa_digits < 32) {
        decode_semi_octet(&bin[pos], oa_digits, frame->sender);
        WriteLog("[PDU parsing] Decoded sender phone number (OA): %s", frame->sender);
    } else {
        strcpy(frame->sender, "UNKNOWN");
        WriteLog("[PDU parsing] Invalid sender length; marked UNKNOWN");
    }
    pos += oa_bytes; 

    // 4. PID 解析
    uint8_t pid = bin[pos++]; 
    WriteLog("[PDU parsing] [4/9] Protocol identifier (PID): 0x%02X", pid);
    if (pos >= bin_len) { free(bin); return false; }
    
    // 5. DCS 编码解析
    frame->dcs = bin[pos++];  
    bool is_7bit = ((frame->dcs & 0x0C) == 0x00);
    bool is_8bit = ((frame->dcs & 0x0C) == 0x04);
    bool is_ucs2 = ((frame->dcs & 0x0C) == 0x08);
    WriteLog("[PDU parsing] [5/9] Encoding scheme (DCS): 0x%02X -> format: %s",
             frame->dcs, is_7bit ? "GSM 7-bit" : (is_ucs2 ? "UCS2-BE" : "8-bit/unknown"));
    if (pos + 7 >= bin_len) { free(bin); return false; }
    
    // 6. SCTS 时间戳解析
    char scts_time[32] = {0};
    decode_semi_octet(&bin[pos], 14, scts_time);
    WriteLog("[PDU parsing] [6/9] Raw service center timestamp (SCTS): %s", scts_time);
    pos += 7;  
    
    // 7. UDL 数据区总长解析
    uint8_t udl = bin[pos++];  
    uint8_t *ud_payload = &bin[pos]; 
    size_t ud_len = is_7bit ? ((udl * 7 + 7) / 8) : udl;
    WriteLog("[PDU parsing] [7/9] User data length (UDL): 0x%02X (%s: %d, binary size: %zu bytes)",
             udl, is_7bit ? "characters" : "bytes", udl, ud_len);

    if (pos + ud_len > bin_len) {
        WriteLog("[PDU parsing] Bounds error: declared user data exceeds PDU size");
        free(bin); return false;
    }
    
    // 8. UDH 链式长短信头深度拆解
    size_t udh_total_len = 0;
    if (has_udh && ud_len > 0) {  
        uint8_t udhl = ud_payload[0];
        udh_total_len = 1 + udhl;
        WriteLog("[PDU parsing] [8/9] User data header (UDH) found; UDHL: %d bytes, total UDH: %zu bytes", udhl, udh_total_len);
        
        if (udhl > 0 && udhl + 1 <= ud_len) {
            size_t ie_pos = 1;
            while (ie_pos + 2 <= (size_t)udhl + 1) {
                uint8_t iei = ud_payload[ie_pos]; 
                uint8_t iedl = ud_payload[ie_pos + 1];
                WriteLog("[PDU parsing] UDH information element -> IEI: 0x%02X, IEDL: %d", iei, iedl);
                
                if (ie_pos + 2 + iedl > (size_t)udhl + 1) break;
                
                if (iei == 0x00 && iedl == 0x03) { 
                    frame->is_concat = true; 
                    frame->is_16bit_ref = false;
                    frame->ref_num = ud_payload[ie_pos + 2]; 
                    frame->total_parts = ud_payload[ie_pos + 3]; 
                    frame->part_num = ud_payload[ie_pos + 4];
                    WriteLog("[PDU parsing] Multipart SMS: 8-bit ref: %d, total parts: %d, current part: %d",
                             frame->ref_num, frame->total_parts, frame->part_num);
                    break;
                } else if (iei == 0x08 && iedl == 0x04) { 
                    frame->is_concat = true; 
                    frame->is_16bit_ref = true;
                    frame->ref_num = (ud_payload[ie_pos + 2] << 8) | ud_payload[ie_pos + 3]; 
                    frame->total_parts = ud_payload[ie_pos + 4]; 
                    frame->part_num = ud_payload[ie_pos + 5];
                    WriteLog("[PDU parsing] Multipart SMS: 16-bit ref: %d, total parts: %d, current part: %d",
                             frame->ref_num, frame->total_parts, frame->part_num);
                    break;
                }
                ie_pos += 2 + iedl;
            }
            
            // 重新校准用户纯正文长度
            if (is_7bit) {
                size_t udh_bits = udh_total_len * 8;
                size_t udh_septets = (udh_bits + 6) / 7;
                frame->text_units = udl > udh_septets ? udl - udh_septets : 0;
                frame->bit_shift = (7 - (udh_bits % 7)) % 7;
                frame->data_len = ud_len - udh_total_len;
            } else {
                frame->data_len = ud_len - udh_total_len;
                frame->text_units = frame->data_len;
            }
        } else {
            WriteLog("[PDU parsing] Format error: invalid declared UDH length");
            free(bin); return false;
        }
    } else {  
        frame->is_concat = false; 
        frame->data_len = ud_len;
        frame->text_units = is_7bit ? udl : ud_len;
        frame->bit_shift = 0;
    }
    
    // 9. 纯正文 Payload 区域截取
    WriteLog("[PDU parsing] [9/9] User data payload size after headers: %zu bytes", frame->data_len);
    if (frame->data_len > sizeof(frame->msg_data) - 1) 
        frame->data_len = sizeof(frame->msg_data) - 1;
    
    if (udh_total_len < ud_len) {
        size_t copy_bytes = is_7bit ? (ud_len - udh_total_len) : frame->data_len;
        if (copy_bytes > sizeof(frame->msg_data) - 1)
            copy_bytes = sizeof(frame->msg_data) - 1;
        memcpy(frame->msg_data, ud_payload + udh_total_len, copy_bytes);
        frame->data_len = copy_bytes;
        frame->msg_data[frame->data_len] = '\0';
    } else {
        frame->data_len = 0;
        frame->msg_data[0] = '\0';
    }
    
    // 打印原始未还原的正文16进制内容
    char raw_ud_hex[256] = {0};
    for(size_t x = 0; x < (frame->data_len > 32 ? 32 : frame->data_len); x++) {
        sprintf(raw_ud_hex + strlen(raw_ud_hex), "%02X ", frame->msg_data[x]);
    }
    WriteLog("[PDU parsing] First 32 bytes of raw user data: [ %s%s]", raw_ud_hex, frame->data_len > 32 ? "..." : "");
    WriteLog("[PDU parsing] Field parsing complete; passing data for decoding and assembly\n");
    
    free(bin);
    return (!frame->is_concat || (frame->total_parts > 0 && frame->part_num <= frame->total_parts));
}

void CloseCurrentSerial() { 
    if (hSerial != INVALID_HANDLE_VALUE) { 
        WriteLog("[Serial] Releasing and closing the serial port...");
        CloseHandle(hSerial); 
        hSerial = INVALID_HANDLE_VALUE; 
    } 
}

HANDLE OpenSingleCom(LPCWSTR portName, DWORD baud) {
    WriteLog("[Hardware] Opening exclusive connection to serial port %ws...", portName);
    HANDLE h = CreateFileW(portName, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    
    SetupComm(h, 64 * 1024, 64 * 1024); 

    DCB dcb = {0}; 
    dcb.DCBlength = sizeof(DCB); 
    GetCommState(h, &dcb);
    dcb.BaudRate = baud; 
    dcb.ByteSize = 8; 
    dcb.Parity = NOPARITY; dcb.StopBits = ONESTOPBIT;
    SetCommState(h, &dcb);
    COMMTIMEOUTS timeouts = {0}; 
    timeouts.ReadIntervalTimeout = 20; 
    timeouts.ReadTotalTimeoutConstant = AT_TEST_TIMEOUT;
    SetCommTimeouts(h, &timeouts); 
    return h;
}

BOOL TestComHasModule(HANDLE hCom) {
    if (hCom == INVALID_HANDLE_VALUE) return FALSE;
    PurgeComm(hCom, PURGE_RXCLEAR | PURGE_TXCLEAR);
    
    if (!SerialWriteAll(hCom, "AT\r\n", 4))
        return FALSE;

    char recvBuf[256] = {0}; 
    size_t recvLen = 0;
    DWORD tickStart = GetTickCount(), readLen = 0;
    while (GetTickCount() - tickStart < 1000) {
        char temp[64] = {0};
        if (ReadFile(hCom, temp, sizeof(temp)-1, &readLen, NULL) && readLen > 0) {
            size_t copy = (size_t)readLen;
            if (recvLen + copy >= sizeof(recvBuf))
                copy = sizeof(recvBuf) - recvLen - 1;

            if (copy > 0) {
                memcpy(recvBuf + recvLen, temp, copy);
                recvLen += copy;
                recvBuf[recvLen] = '\0';
            }

            if (strstr(recvBuf, "OK") || strstr(recvBuf, "ok")) return TRUE;
        }
        Sleep(20);
    }
    return FALSE;
}

BOOL AutoDetectComPort() {
    WCHAR portName[32];
    WriteLog("[Hardware detection] Scanning for Air780 serial ports [COM1 ~ COM%d]...", MAX_COM_NUM);
    for (int i = 1; i <= MAX_COM_NUM; i++) {
        swprintf_s(portName, sizeof(portName) / sizeof(portName[0]), L"COM%d", i);
        HANDLE hTest = OpenSingleCom(portName, BAUD_RATE);
        if (hTest == INVALID_HANDLE_VALUE) continue;
        if (TestComHasModule(hTest)) { 
            wcscpy_s(g_ValidComPort, _countof(g_ValidComPort), portName); 
            CloseHandle(hTest); 
            WriteLog("[Hardware detection] Air780 module found on port: %ws", portName);
            return TRUE; 
        }
        CloseHandle(hTest);
    }
    WriteLog("[Hardware detection] Warning: no responding Air780 module found on scanned ports");
    return FALSE;
}

void free_pending_sms(PendingSMS *node) {
    if (!node) return;
    SMSPartNode *p = node->parts_head;
    while(p) { 
        SMSPartNode *n = p->next; 
        free(p->data); free(p); p = n; 
    }
    if (node->prev) node->prev->next = node->next;
    if (node->next) node->next->prev = node->prev;
    if (node == pending_queue_head) pending_queue_head = node->next;
    free(node);
}

static char *decode_pending_parts(PendingSMS *node) {
    if (!node || !node->parts_head) return NULL;

    size_t input_bytes = 0;
    size_t text_units = 0;
    for (SMSPartNode *part = node->parts_head; part; part = part->next) {
        input_bytes += part->data_len;
        text_units += part->text_units;
    }
    size_t output_capacity = input_bytes * 3 + text_units + 2;
    char *output = (char *)calloc(1, output_capacity);
    if (!output) return NULL;

    size_t output_length = 0;
    for (SMSPartNode *part = node->parts_head; part; part = part->next) {
        size_t part_capacity = part->data_len * 3 + part->text_units + 2;
        char *decoded = (char *)calloc(1, part_capacity);
        if (!decoded) {
            free(output);
            return NULL;
        }

        bool success;
        if ((node->dcs & 0x0C) == 0x00) {
            success = gsm7bit_to_utf8(part->data, part->text_units, decoded,
                                      part_capacity, part->bit_shift);
        } else {
            success = ucs2be_to_utf8(part->data, part->data_len, decoded,
                                     part_capacity);
        }
        if (!success) {
            free(decoded);
            free(output);
            return NULL;
        }

        size_t decoded_length = strlen(decoded);
        if (decoded_length > output_capacity - output_length - 1) {
            free(decoded);
            free(output);
            return NULL;
        }
        memcpy(output + output_length, decoded, decoded_length);
        output_length += decoded_length;
        output[output_length] = '\0';
        free(decoded);
    }
    return output;
}

static void flush_incomplete_pending_sms(PendingSMS *node) {
    if (!node || node->arrived_count == 0 || !node->parts_head) return;

    char *utf8 = decode_pending_parts(node);
    if (utf8) {
        char *final_msg = (char *)malloc(strlen(utf8) + 96);
        if (final_msg) {
            snprintf(final_msg, strlen(utf8) + 96,
                     "[PARTIAL %d/%d] %s",
                     node->arrived_count, node->total_parts, utf8);
            dispatch_decoded_sms(node->sender, node->ref_num, node->is_16bit_ref, final_msg, -2);
            free(final_msg);
        }
        free(utf8);
    }
}

void handle_sms_frame(int raw_table_id, SMSFrame *frame) {
    WriteLog("[Frame trace] raw_id=%d sender=%s concat=%d ref=%d part=%d/%d dcs=0x%02X payload=%zu units=%zu shift=%zu",
             raw_table_id,
             frame->sender,
             frame->is_concat ? 1 : 0,
             frame->ref_num,
             frame->part_num,
             frame->total_parts,
             frame->dcs,
             frame->data_len,
             frame->text_units,
             frame->bit_shift);

    if (!frame->is_concat) {
        char utf8_buf[4096];
        WriteLog("[Single-part SMS] Decoding and routing message...");
        
        bool success = false;
        if ((frame->dcs & 0x0C) == 0x00) {
            success = gsm7bit_to_utf8(frame->msg_data, frame->text_units,
                                      utf8_buf, sizeof(utf8_buf), frame->bit_shift);
        } else {
            success = ucs2be_to_utf8(frame->msg_data, frame->data_len, utf8_buf, sizeof(utf8_buf));
        }

        if (success) {
            dispatch_decoded_sms(frame->sender, 0, false, utf8_buf, 0);
            char sql[128]; 
            snprintf(sql, sizeof(sql), "UPDATE raw_sms SET status=1 WHERE id=%d", raw_table_id); 
            if (db_query_with_reconnect(&mysql, sql, "SMS status") != 0) {
                WriteLog("[SMS status] Failed to update raw_sms status, ID=%d", raw_table_id);
            }
        }
        return;
    }
    
    WriteLog("[Multipart SMS] Looking up message fragments, ref: %d", frame->ref_num);
    PendingSMS *target = NULL;
    for(PendingSMS *c = pending_queue_head; c; c = c->next) {
        if(strcmp(c->sender, frame->sender) == 0 && c->ref_num == frame->ref_num) { target = c; break; }
    }
    if(!target) {
        WriteLog("[Multipart SMS] First fragment for ref %d received; creating buffer...", frame->ref_num);
        target = calloc(1, sizeof(PendingSMS)); 
        strcpy(target->sender, frame->sender);
        target->ref_num = frame->ref_num; 
        target->is_16bit_ref = frame->is_16bit_ref;
        target->dcs = frame->dcs;
        target->total_parts = frame->total_parts; 
        target->first_seen = time(NULL);
        target->next = pending_queue_head; 
        if(pending_queue_head) pending_queue_head->prev = target;
        pending_queue_head = target;
    }

    if (target) {
        WriteLog("[Multipart SMS] Buffer found ref=%d sender=%s received=%d/%d first_part_wait=%lld seconds",
                 target->ref_num,
                 target->sender,
                 target->arrived_count,
                 target->total_parts,
                 (long long)(time(NULL) - target->first_seen));
    }
    
    for(SMSPartNode *p = target->parts_head; p; p = p->next) { 
        if(p->part_num == frame->part_num) {
            WriteLog("[Multipart SMS] Duplicate fragment %d ignored", frame->part_num);
            return; 
        }
    }
    
    SMSPartNode *np = malloc(sizeof(SMSPartNode));
    if (!np) return;
    np->part_num = frame->part_num; 
    np->data_len = frame->data_len;
    np->text_units = frame->text_units;
    np->bit_shift = frame->bit_shift;
    np->data = malloc(frame->data_len);
    if (!np->data) {
        free(np);
        return;
    }
    memcpy(np->data, frame->msg_data, frame->data_len); 
    np->next = NULL;

    if(!target->parts_head || target->parts_head->part_num > frame->part_num) { 
        np->next = target->parts_head; target->parts_head = np; 
    } else {
        SMSPartNode *cur = target->parts_head;
        while(cur->next && cur->next->part_num < frame->part_num) cur = cur->next;
        np->next = cur->next; cur->next = np;
    }
    target->arrived_count++;
    WriteLog("[Multipart SMS] Fragment stored (%d/%d)", target->arrived_count, target->total_parts);

    if (target->arrived_count < target->total_parts) {
        char missing_parts[256] = {0};
        size_t used = 0;
        for (uint8_t i = 1; i <= target->total_parts; i++) {
            bool found = false;
            for (SMSPartNode *p = target->parts_head; p; p = p->next) {
                if (p->part_num == i) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                int w = snprintf(missing_parts + used,
                                 sizeof(missing_parts) - used,
                                 used == 0 ? "%u" : ",%u",
                                 i);
                if (w <= 0 || (size_t)w >= sizeof(missing_parts) - used) break;
                used += (size_t)w;
            }
        }
        WriteLog("[Multipart SMS] Ref=%d still waiting for parts: [%s]", target->ref_num,
                 missing_parts[0] ? missing_parts : "unknown");
    }
    
    char sql[128]; 
    snprintf(sql, sizeof(sql), "UPDATE raw_sms SET status=1 WHERE id=%d", raw_table_id); 
    if (db_query_with_reconnect(&mysql, sql, "SMS status") != 0) {
        WriteLog("[SMS status] Failed to update raw_sms status, ID=%d", raw_table_id);
    }

    if(target->arrived_count == target->total_parts) {
        WriteLog("[Multipart SMS] All fragments received; assembling message...");
        char *utf8 = decode_pending_parts(target);
        if (utf8) {
            dispatch_decoded_sms(target->sender, target->ref_num, target->is_16bit_ref, utf8, 0);
            free(utf8);
        }
        free_pending_sms(target);
    }
}

void run_garbage_collection() {
    time_t now = time(NULL); PendingSMS *curr = pending_queue_head;
    while(curr) { 
        PendingSMS *next = curr->next; 
        if(now - curr->first_seen > g_cfg.segment_timeout_sec) { 
            WriteLog("[Memory cleanup] Discarding expired incomplete multipart SMS (ref: %d, sender: %s)",
                     curr->ref_num, curr->sender);
            flush_incomplete_pending_sms(curr);
            free_pending_sms(curr); 
        } 
        curr = next; 
    }
}

// ===================== 解析器：仅处理 URC +CMT 实时上报 =====================
void ParsePduSmsResponse(char* atResp) {
    static char streamBuf[AT_BUF];
    static size_t streamLen = 0;
    static bool isLiveCmtReport = false;
    static DWORD lastPartialLogTick = 0;

    if (!atResp || atResp[0] == '\0') return;

    size_t inLen = strlen(atResp);
    if (inLen == 0) return;

    if (strstr(atResp, "+CMT:") || strstr(atResp, "ERROR")) {
        WriteLog("[Parser] Received serial fragment %zu bytes cmt=%d",
                 inLen, isLiveCmtReport ? 1 : 0);
    }

    if (inLen >= sizeof(streamBuf)) {
        atResp += (inLen - (sizeof(streamBuf) - 1));
        inLen = sizeof(streamBuf) - 1;
    }

    if (streamLen + inLen >= sizeof(streamBuf)) {
        size_t drop = (streamLen + inLen) - (sizeof(streamBuf) - 1);
        if (drop >= streamLen) {
            streamLen = 0;
        } else {
            memmove(streamBuf, streamBuf + drop, streamLen - drop);
            streamLen -= drop;
        }
        streamBuf[streamLen] = '\0';
        WriteLog("[Serial buffer] Receive buffer nearly full; discarded oldest %zu bytes", drop);
    }

    memcpy(streamBuf + streamLen, atResp, inLen);
    streamLen += inLen;
    streamBuf[streamLen] = '\0';

    size_t cursor = 0;
    size_t parsedLineCount = 0;
    while (cursor < streamLen) {
        char *eol = strstr(streamBuf + cursor, "\r\n");
        if (!eol) break;

        size_t lineLen = (size_t)(eol - (streamBuf + cursor));
        if (lineLen > 0) {
            char line[2048];
            size_t copyLen = lineLen;
            if (copyLen >= sizeof(line))
                copyLen = sizeof(line) - 1;

            memcpy(line, streamBuf + cursor, copyLen);
            line[copyLen] = '\0';

            if (strstr(line, "+CIEV:") != NULL) {
                /* Ignore noisy modem indication lines unrelated to SMS payload. */
            } else if (strstr(line, "+CMT:") != NULL) {
                isLiveCmtReport = true;
                WriteLog("[Data flow] Received live notification (+CMT event)");
            } else if (isLiveCmtReport && strlen(line) > 10 && !strstr(line, "OK")) {
                WriteLog("[Database insert] Raw PDU: %s", line);
                char sql[AT_BUF + 256], raw_esc[AT_BUF];
                mysql_real_escape_string(mysql, raw_esc, line, strlen(line));

                sprintf(sql, "INSERT INTO raw_sms(msg_index, raw_content, status) VALUES(0, '%s', 0)", raw_esc);

                if (db_query_with_reconnect(&mysql, sql, "Database insert") == 0) {
                    int last_id = (int)mysql_insert_id(mysql);
                    WriteLog("[Database insert] Raw PDU stored in raw_sms (ID: %d)", last_id);
                    SMSFrame frame;
                    if (parse_raw_pdu(line, &frame)) {
                        handle_sms_frame(last_id, &frame);
                    } else {
                        WriteLog("[PDU error] parse_raw_pdu failed to decode the PDU");
                    }
                } else {
                    WriteLog("[Database error] Failed to insert raw_sms: %s", mysql_error(mysql));
                }

                isLiveCmtReport = false;
                WriteLog("[Parser] PDU processing complete; state reset cmt=%d", isLiveCmtReport ? 1 : 0);
            } else if (strlen(line) > 0 && strstr(line, "OK") == NULL && strstr(line, "+CIEV:") == NULL) {
                WriteLog("[Parser] Line skipped by PDU processing cmt=%d line=%s",
                         isLiveCmtReport ? 1 : 0,
                         line);
            }
        }

        parsedLineCount++;

        cursor = (size_t)(eol - streamBuf) + 2;
    }

    if (parsedLineCount > 0) {
        WriteLog("[Parser] Cycle complete lines=%zu remaining_buffer=%zu cmt=%d",
                 parsedLineCount, streamLen - cursor, isLiveCmtReport ? 1 : 0);
    }

    if (cursor == 0 && streamLen > 0) {
        DWORD nowTick = GetTickCount();
        if (nowTick - lastPartialLogTick >= 5000) {
            WriteLog("[Parser] Incomplete line; waiting for more bytes. Buffer=%zu bytes", streamLen);
            lastPartialLogTick = nowTick;
        }
    }

    if (cursor > 0) {
        size_t remain = streamLen - cursor;
        memmove(streamBuf, streamBuf + cursor, remain);
        streamLen = remain;
        streamBuf[streamLen] = '\0';
    }
}

// ===================== 系统初始化与数据表建立 =====================
BOOL TablesAndMysqlInit() {
    WriteLog("[Initialization] Connecting to the database...");
    mysql = db_connect(); 
    if (!mysql) return FALSE;
        
    if (db_query_with_reconnect(&mysql, "CREATE TABLE IF NOT EXISTS raw_sms (id INT AUTO_INCREMENT PRIMARY KEY, msg_index INT, raw_content TEXT, receive_time TIMESTAMP DEFAULT CURRENT_TIMESTAMP, status INT) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;", "Initialization") != 0) {
        return FALSE;
    }
    if (db_query_with_reconnect(&mysql, "CREATE TABLE IF NOT EXISTS decoded_sms (id INT AUTO_INCREMENT PRIMARY KEY, sender VARCHAR(32), ref_num INT, is_16bit TINYINT, message_content TEXT, target_wxid VARCHAR(128), send_status INT DEFAULT 0, receive_time TIMESTAMP DEFAULT CURRENT_TIMESTAMP) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;", "Initialization") != 0) {
        return FALSE;
    }
    db_query_with_reconnect(&mysql, "ALTER TABLE decoded_sms ADD COLUMN target_wxid VARCHAR(128);", "Initialization");
    db_query_with_reconnect(&mysql, "ALTER TABLE decoded_sms ADD COLUMN send_status INT DEFAULT 0;", "Initialization");
    
    WriteLog("[Initialization] Required SMS tables checked/created; connection ready");
    return TRUE;
}

// ===================== 主循环实时双向捕获模型 =====================
void ServiceWorkLoop() {
    for (;;) {
        bool init_ok = true;

        if (!AutoDetectComPort()) {
            WriteLog("[Service] Air780 serial port not found; retrying in 5 seconds");
            init_ok = false;
        } else if ((hSerial = OpenSingleCom(g_ValidComPort, BAUD_RATE)) == INVALID_HANDLE_VALUE) {
            WriteLog("[Service] Failed to open serial port; retrying in 5 seconds");
            init_ok = false;
        } else if (!TablesAndMysqlInit()) {
            WriteLog("[Service] Database initialization failed; retrying in 5 seconds");
            init_ok = false;
        }

        if (init_ok) {
            break;
        }

        CloseCurrentSerial();
        if (mysql) {
            mysql_close(mysql);
            mysql = NULL;
        }

        if (!g_bDebugMode) {
            if (WaitForSingleObject(g_hStopEvent, 5000) == WAIT_OBJECT_0) {
                return;
            }
        } else {
            Sleep(5000);
        }
    }

    WriteLog("[Service] Connection ready; configuring Air780 notifications...");
    
    char buf[32] = {0};
    
    if (!SerialWriteAll(hSerial, "AT+CMGF=0\r\n", 11)) {
        WriteLog("[Configuration error] Failed to write AT+CMGF=0 to serial port");
        return;
    }
    if (SerialCollectUntilQuiet(hSerial, buf, sizeof(buf), 1500, 150) && strstr(buf, "OK"))
        WriteLog("[Configuration] AT+CMGF=0 PDU mode configured");
    else {
        WriteLog("[Configuration error] AT+CMGF=0 response rejected; modem initialization blocked");
        return;
    }
    
    if (!SerialWriteAll(hSerial, "AT+CNMI=2,2,0,0,0\r\n", 19)) {
        WriteLog("[Configuration error] Failed to write AT+CNMI to serial port");
        return;
    }
    buf[0] = '\0';
    if (SerialCollectUntilQuiet(hSerial, buf, sizeof(buf), 1500, 150) && strstr(buf, "OK"))
        WriteLog("[Configuration] AT+CNMI=2,2,0,0,0 notifications configured");
    else {
        WriteLog("[Configuration error] AT+CNMI did not return OK; live notifications may be unavailable");
        return;
    }

    PurgeComm(hSerial, PURGE_RXCLEAR | PURGE_TXCLEAR);
    WriteLog("[Service] ===============================================");
    WriteLog("[Service] Main loop ready; polling every 100ms");
    WriteLog("[Service] ===============================================");

    while (1) {
        char resp[AT_BUF] = {0};
        static DWORD lastRxTick = 0;
        static DWORD lastIdleLogTick = 0;
        static DWORD lastCnmiCheckTick = 0;
        static DWORD lastSmsEventTick = 0;
        static int onlyOkPollStreak = 0;

        if (lastRxTick == 0) {
            lastRxTick = GetTickCount();
            lastIdleLogTick = lastRxTick;
            lastCnmiCheckTick = lastRxTick;
            lastSmsEventTick = lastRxTick;
        }
        
        if (!g_bDebugMode) {
            if (WaitForSingleObject(g_hStopEvent, 100) == WAIT_OBJECT_0) break; 
        } else {
            Sleep(100);
        }

        if (SerialCollectUntilQuiet(hSerial, resp, sizeof(resp), 300, 50)) {
            size_t rxLen = strlen(resp);
            lastRxTick = GetTickCount();
            int hasCmt = strstr(resp, "+CMT:") ? 1 : 0;
            int hasOk = strstr(resp, "OK") ? 1 : 0;
            WriteLog("[Receive loop] Serial data received %zu bytes CMT=%d OK=%d",
                     rxLen, hasCmt, hasOk);

            if (hasCmt) {
                lastSmsEventTick = lastRxTick;
                onlyOkPollStreak = 0;
            } else if (hasOk) {
                onlyOkPollStreak++;
            }
            ParsePduSmsResponse(resp);
        } else {
            DWORD nowTick = GetTickCount();
            if (nowTick - lastIdleLogTick >= 15000) {
                WriteLog("[Receive loop] Idle: no data received for %lu ms", (unsigned long)(nowTick - lastRxTick));
                lastIdleLogTick = nowTick;
            }
        }
        
        {
            DWORD nowTick = GetTickCount();
            DWORD noSmsMs = nowTick - lastSmsEventTick;
            if (noSmsMs >= 60000 && (nowTick - lastCnmiCheckTick >= 60000)) {
                char chk[BUF_LEN] = {0};
                char setAck[BUF_LEN] = {0};
                char cpms[BUF_LEN] = {0};

                WriteLog("[URC recovery] No +CMT for %lu ms; checking and resetting CNMI (OK count=%d)",
                         (unsigned long)noSmsMs, onlyOkPollStreak);

                if (SerialWriteAll(hSerial, "AT+CPMS?\r\n", 10) &&
                    SerialCollectUntilQuiet(hSerial, cpms, sizeof(cpms), 1200, 120)) {
                    char p0[256];
                    BuildPreview(cpms, p0, sizeof(p0));
                    WriteLog("[URC recovery] AT+CPMS? response: %s", p0[0] ? p0 : "<empty>");
                } else {
                    WriteLog("[URC recovery] AT+CPMS? query failed");
                }

                if (SerialWriteAll(hSerial, "AT+CNMI?\r\n", 10) &&
                    SerialCollectUntilQuiet(hSerial, chk, sizeof(chk), 1200, 120)) {
                    char preview[256];
                    BuildPreview(chk, preview, sizeof(preview));
                    WriteLog("[URC recovery] AT+CNMI? response: %s", preview[0] ? preview : "<empty>");
                } else {
                    WriteLog("[URC recovery] AT+CNMI? query failed");
                }

                if (SerialWriteAll(hSerial, "AT+CNMI=2,2,0,0,0\r\n", 19) &&
                    SerialCollectUntilQuiet(hSerial, setAck, sizeof(setAck), 1200, 120)) {
                    char preview2[256];
                    BuildPreview(setAck, preview2, sizeof(preview2));
                    WriteLog("[URC recovery] CNMI reset response: %s", preview2[0] ? preview2 : "<empty>");
                } else {
                    WriteLog("[URC recovery] CNMI reset failed; serial port may be in an error state");
                }

                lastCnmiCheckTick = nowTick;
                onlyOkPollStreak = 0;
            }
        }
        
        run_garbage_collection();
    }
    CloseCurrentSerial();
    if(mysql) mysql_close(mysql);
}

// ===================== Windows 服务基础框架 =====================
DWORD WINAPI ServiceHandlerEx(DWORD dwControl, DWORD dwEventType, LPVOID lpEventData, LPVOID lpContext) {
    if (dwControl == SERVICE_CONTROL_STOP) {
        WriteLog("[Service control] Received STOP request from Windows Service Control Manager...");
        g_ServiceStatus.dwCurrentState = SERVICE_STOP_PENDING; 
        SetServiceStatus(g_hStatusHandle, &g_ServiceStatus);
        SetEvent(g_hStopEvent); return NO_ERROR;
    }
    SetServiceStatus(g_hStatusHandle, &g_ServiceStatus); return NO_ERROR;
}

void CoreBusinessInit() {
    init_exe_dir();
    config_set_defaults();
    
    load_config_from_exe_dir();

    char resolved_log_path[MAX_PATH];
    if (sms_resolve_log_path(resolved_log_path, sizeof(resolved_log_path),
                             g_exe_dir[0] ? g_exe_dir : ".", g_cfg.log_path) == 0) {
        snprintf(g_cfg.log_path, sizeof(g_cfg.log_path), "%s", resolved_log_path);
        log_fp = fopen(g_cfg.log_path, "a+");
    } else {
        fprintf(stderr, "[WARN] log path is too long: %s\n", g_cfg.log_path);
        OutputDebugStringA("[WARN] log path is too long\n");
        log_fp = NULL;
    }

    curl_global_init(CURL_GLOBAL_ALL);

    if (!log_fp) {
        fprintf(stderr, "[WARN] failed to open log file: %s\n", g_cfg.log_path);
        OutputDebugStringA("[WARN] failed to open log file\n");
    }

    WriteLog("[Configuration] WECHAT_SEND_API_URL=%s", g_cfg.wechat_send_api_url);
    WriteLog("[Configuration] WECHAT_EXEC_SQL_URL=%s", g_cfg.wechat_exec_sql_url);
    WriteLog("[Configuration] FALLBACK_WXID=%s", g_cfg.fallback_wxid);
    WriteLog("[Configuration] DB_HOST=%s DB_NAME=%s DB_USER=%s", g_cfg.db_host, g_cfg.db_name, g_cfg.db_user);
    WriteLog("[Configuration] ALLOWED_SENDERS=%s COMMAND_INTERVAL_SEC=%d COMMAND_BATCH_SIZE=%d",
             g_cfg.allowed_senders, g_cfg.command_interval_sec, g_cfg.command_batch_size);
    WriteLog("[Configuration] LOG_PATH=%s CACHE_REFRESH_INTERVAL_SEC=%d SEGMENT_TIMEOUT_SEC=%d",
             g_cfg.log_path, g_cfg.cache_refresh_interval_sec, g_cfg.segment_timeout_sec);

    WriteLog("[Startup] ----------------------------------------------------");
    WriteLog("[Startup] Loading MySQL routing mappings...");
    cache_full_refresh();

    g_cache_thread = CreateThread(NULL, 0, CacheRefreshThreadProc, NULL, 0, NULL);
    if (!g_cache_thread) {
        WriteLog("[Startup] Error: failed to start route cache refresh thread");
    }
    
    if (pthread_create(&g_push_thread, NULL, WeChatAsyncPushThreadProc, NULL) == 0) {
        g_push_thread_started = true;
    } else {
        WriteLog("[Startup] Error: failed to start asynchronous WeChat sender thread");
    }

    if (pthread_create(&g_command_thread, NULL, SmsCommandWorkerThreadProc, NULL) == 0) {
        g_command_thread_started = true;
    } else {
        WriteLog("[Startup] Error: failed to start SMS command thread");
    }

    WriteLog("[Startup] Infrastructure threads started; gateway is ready");
}

static void StopBackgroundThreads(void) {
    if (g_hStopEvent) SetEvent(g_hStopEvent);

    if (g_push_thread_started) {
        pthread_join(g_push_thread, NULL);
        g_push_thread_started = false;
    }
    if (g_command_thread_started) {
        pthread_join(g_command_thread, NULL);
        g_command_thread_started = false;
    }
    if (g_cache_thread) {
        WaitForSingleObject(g_cache_thread, INFINITE);
        CloseHandle(g_cache_thread);
        g_cache_thread = NULL;
    }
}

VOID WINAPI ServiceMain(DWORD argc, LPTSTR* argv) {
    g_hStatusHandle = RegisterServiceCtrlHandlerEx(argv[0], ServiceHandlerEx, NULL);
    g_ServiceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS; g_ServiceStatus.dwCurrentState = SERVICE_START_PENDING;
    g_ServiceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP; SetServiceStatus(g_hStatusHandle, &g_ServiceStatus);

    g_hStopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    
    CoreBusinessInit();

    g_ServiceStatus.dwCurrentState = SERVICE_RUNNING; SetServiceStatus(g_hStatusHandle, &g_ServiceStatus);
    ServiceWorkLoop();
    
    StopBackgroundThreads();
    curl_global_cleanup(); if (log_fp) fclose(log_fp);
    CloseHandle(g_hStopEvent);
    g_ServiceStatus.dwCurrentState = SERVICE_STOPPED; SetServiceStatus(g_hStatusHandle, &g_ServiceStatus);
}

int main(int argc, char* argv[]) {
    if (argc >= 2) {
        WCHAR binPath[MAX_PATH];
        GetModuleFileNameW(NULL, binPath, _countof(binPath));
        SC_HANDLE hSCM = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
        if (!hSCM) {
            printf("Failed to open Service Control Manager, error code=%lu\n", (unsigned long)GetLastError());
            return 1;
        }

        if (_stricmp(argv[1], "install") == 0) {
            SC_HANDLE hS = CreateServiceW(
                hSCM,
                SERVICE_NAME_W,
                SERVICE_DISPLAY_W,
                SERVICE_ALL_ACCESS,
                SERVICE_WIN32_OWN_PROCESS,
                SERVICE_AUTO_START,
                SERVICE_ERROR_NORMAL,
                binPath,
                NULL,
                NULL,
                NULL,
                NULL,
                NULL
            );

            if (!hS && GetLastError() == ERROR_SERVICE_EXISTS) {
                hS = OpenServiceW(hSCM, SERVICE_NAME_W, SERVICE_ALL_ACCESS);
            }

            if (hS) {
                SERVICE_DESCRIPTIONW desc = { SERVICE_DESC_W };
                ChangeServiceConfig2W(hS, SERVICE_CONFIG_DESCRIPTION, &desc);
                CloseServiceHandle(hS);
                CloseServiceHandle(hSCM);
                printf("Service installed successfully.\n");
                return 0;
            }

            printf("Failed to install service, error code=%lu\n", (unsigned long)GetLastError());
            CloseServiceHandle(hSCM);
            return 1;
        } else if (_stricmp(argv[1], "uninstall") == 0) {
            SC_HANDLE hS = OpenServiceW(hSCM, SERVICE_NAME_W, SERVICE_ALL_ACCESS);
            if (hS) {
                SERVICE_STATUS status;
                ControlService(hS, SERVICE_CONTROL_STOP, &status);
                DeleteService(hS);
                CloseServiceHandle(hS);
                CloseServiceHandle(hSCM);
                printf("Service uninstalled successfully.\n");
                return 0;
            }

            printf("Failed to uninstall service, error code=%lu\n", (unsigned long)GetLastError());
            CloseServiceHandle(hSCM);
            return 1;
        } 
        else if (_stricmp(argv[1], "debug") == 0) {
            g_bDebugMode = true;
            printf("==================================================\n");
            printf("  Entering console debug mode (press Ctrl+C to exit)   \n");
            printf("==================================================\n");
            
            g_hStopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
            CoreBusinessInit();
            ServiceWorkLoop();

            StopBackgroundThreads();
            curl_global_cleanup(); if (log_fp) fclose(log_fp);
            CloseHandle(g_hStopEvent);
            g_hStopEvent = NULL;
            return 0;
        }

        CloseServiceHandle(hSCM);
    }
    
    SERVICE_TABLE_ENTRY ServiceTable[] = { { SERVICE_NAME_A, ServiceMain }, { NULL, NULL } };
    StartServiceCtrlDispatcher(ServiceTable); return 0;
}
