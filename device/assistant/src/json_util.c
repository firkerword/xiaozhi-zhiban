/**
 * @file json_util.c
 * @brief 零分配、长度受限 JSON 解析/转义实现（详见 json_util.h）
 */
#include "json_util.h"
#include <string.h>

/* ---------------- 内部扫描 ---------------- */

static inline void skip_ws(const char **pp, const char *end)
{
    const char *p = *pp;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        p++;
    *pp = p;
}

static inline int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* p 指向 '"'; 成功时把 *pp 移到结束引号之后 */
static int scan_string(const char **pp, const char *end)
{
    const char *p = *pp;
    if (p >= end || *p != '"') return -1;
    p++;
    while (p < end) {
        unsigned char c = (unsigned char)*p++;
        if (c == '"') {
            *pp = p;
            return 0;
        }
        if (c < 0x20) return -1; /* 未转义控制字符非法 */
        if (c == '\\') {
            if (p >= end) return -1;
            char e = *p++;
            if (e == 'u') {
                for (int i = 0; i < 4; i++) {
                    if (p >= end || hex_val(*p) < 0) return -1;
                    p++;
                }
            } else if (e == '"' || e == '\\' || e == '/' || e == 'b' ||
                       e == 'f' || e == 'n' || e == 'r' || e == 't') {
                /* ok */
            } else {
                return -1;
            }
        }
    }
    return -1; /* 未闭合 */
}

static int scan_number(const char **pp, const char *end)
{
    const char *p = *pp;
    if (p < end && *p == '-') p++;
    if (p >= end) return -1;
    if (*p == '0') {
        p++;
    } else if (*p >= '1' && *p <= '9') {
        while (p < end && *p >= '0' && *p <= '9') p++;
    } else {
        return -1;
    }
    if (p < end && *p == '.') {
        p++;
        if (p >= end || *p < '0' || *p > '9') return -1;
        while (p < end && *p >= '0' && *p <= '9') p++;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < end && (*p == '+' || *p == '-')) p++;
        if (p >= end || *p < '0' || *p > '9') return -1;
        while (p < end && *p >= '0' && *p <= '9') p++;
    }
    *pp = p;
    return 0;
}

static int scan_value(const char **pp, const char *end, int depth);

static int scan_object(const char **pp, const char *end, int depth)
{
    const char *p = *pp;
    if (p >= end || *p != '{') return -1;
    p++;
    skip_ws(&p, end);
    if (p < end && *p == '}') {
        *pp = p + 1;
        return 0;
    }
    for (;;) {
        skip_ws(&p, end);
        if (p >= end || *p != '"') return -1;
        if (scan_string(&p, end) != 0) return -1;
        skip_ws(&p, end);
        if (p >= end || *p != ':') return -1;
        p++;
        skip_ws(&p, end);
        if (scan_value(&p, end, depth + 1) != 0) return -1;
        skip_ws(&p, end);
        if (p >= end) return -1;
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '}') {
            *pp = p + 1;
            return 0;
        }
        return -1;
    }
}

static int scan_array(const char **pp, const char *end, int depth)
{
    const char *p = *pp;
    if (p >= end || *p != '[') return -1;
    p++;
    skip_ws(&p, end);
    if (p < end && *p == ']') {
        *pp = p + 1;
        return 0;
    }
    for (;;) {
        skip_ws(&p, end);
        if (scan_value(&p, end, depth + 1) != 0) return -1;
        skip_ws(&p, end);
        if (p >= end) return -1;
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == ']') {
            *pp = p + 1;
            return 0;
        }
        return -1;
    }
}

static int scan_value(const char **pp, const char *end, int depth)
{
    if (depth > JSON_MAX_DEPTH) return -1;
    const char *p = *pp;
    if (p >= end) return -1;
    switch (*p) {
    case '{':
        return scan_object(pp, end, depth);
    case '[':
        return scan_array(pp, end, depth);
    case '"':
        return scan_string(pp, end);
    case 't':
        if (end - p >= 4 && memcmp(p, "true", 4) == 0) { *pp = p + 4; return 0; }
        return -1;
    case 'f':
        if (end - p >= 5 && memcmp(p, "false", 5) == 0) { *pp = p + 5; return 0; }
        return -1;
    case 'n':
        if (end - p >= 4 && memcmp(p, "null", 4) == 0) { *pp = p + 4; return 0; }
        return -1;
    default:
        return scan_number(pp, end);
    }
}

static json_type_t value_type(const char *p, const char *end)
{
    if (p >= end) return JSON_INVALID;
    switch (*p) {
    case '{': return JSON_OBJECT;
    case '[': return JSON_ARRAY;
    case '"': return JSON_STRING;
    case 't':
    case 'f': return JSON_BOOL;
    case 'n': return JSON_NULL;
    default:  return JSON_NUMBER;
    }
}

int json_parse_value(const char *json, size_t len, json_val_t *out)
{
    if (!json || !out) return -1;
    const char *end = json + len;
    const char *p = json;
    skip_ws(&p, end);
    if (p >= end) return -1;
    const char *start = p;
    json_type_t t = value_type(p, end);
    if (scan_value(&p, end, 1) != 0) return -1;
    out->start = start;
    out->len = (size_t)(p - start);
    out->type = t;
    return 0;
}

/* 解码原始字符串内容（s 指向首字符，len 为引号之间的长度） */
static int decode_string_content(const char *s, size_t len, char *out, int out_size)
{
    if (!out || out_size <= 0) return -1;
    const char *p = s;
    const char *end = s + len;
    int o = 0;
    int cap = out_size - 1;
    int truncated = 0;

    while (p < end) {
        unsigned char c = (unsigned char)*p++;
        char tmp[4];
        int n = 0;

        if (c == '\\') {
            if (p >= end) break;
            char e = *p++;
            switch (e) {
            case '"':  tmp[0] = '"';  n = 1; break;
            case '\\': tmp[0] = '\\'; n = 1; break;
            case '/':  tmp[0] = '/';  n = 1; break;
            case 'b':  tmp[0] = '\b'; n = 1; break;
            case 'f':  tmp[0] = '\f'; n = 1; break;
            case 'n':  tmp[0] = '\n'; n = 1; break;
            case 'r':  tmp[0] = '\r'; n = 1; break;
            case 't':  tmp[0] = '\t'; n = 1; break;
            case 'u': {
                if (end - p < 4) { out[o] = '\0'; return -1; }
                uint32_t cp = 0;
                for (int i = 0; i < 4; i++) {
                    int hv = hex_val(p[i]);
                    if (hv < 0) { out[o] = '\0'; return -1; }
                    cp = (cp << 4) | (uint32_t)hv;
                }
                p += 4;
                /* 处理 UTF-16 代理对 */
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                        uint32_t lo = 0;
                        int ok = 1;
                        for (int i = 0; i < 4; i++) {
                            int hv = hex_val(p[2 + i]);
                            if (hv < 0) { ok = 0; break; }
                            lo = (lo << 4) | (uint32_t)hv;
                        }
                        if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                            p += 6;
                        } else {
                            cp = 0xFFFDu;
                        }
                    } else {
                        cp = 0xFFFDu;
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    cp = 0xFFFDu;
                }
                if (cp < 0x80) {
                    tmp[0] = (char)cp; n = 1;
                } else if (cp < 0x800) {
                    tmp[0] = (char)(0xC0 | (cp >> 6));
                    tmp[1] = (char)(0x80 | (cp & 0x3F));
                    n = 2;
                } else if (cp < 0x10000) {
                    tmp[0] = (char)(0xE0 | (cp >> 12));
                    tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    tmp[2] = (char)(0x80 | (cp & 0x3F));
                    n = 3;
                } else {
                    tmp[0] = (char)(0xF0 | (cp >> 18));
                    tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    tmp[3] = (char)(0x80 | (cp & 0x3F));
                    n = 4;
                }
                break;
            }
            default:
                /* 兼容旧实现: 未知转义按字符本身处理 */
                tmp[0] = e; n = 1; break;
            }
        } else if (c < 0x80) {
            tmp[0] = (char)c; n = 1;
        } else {
            /* 原样保留 UTF-8 序列, 但按完整字符截断 */
            int extra = 0;
            if ((c & 0xE0) == 0xC0) extra = 1;
            else if ((c & 0xF0) == 0xE0) extra = 2;
            else if ((c & 0xF8) == 0xF0) extra = 3;
            if (p + extra > end) { truncated = 1; break; }
            tmp[0] = (char)c;
            for (int i = 1; i <= extra; i++) tmp[i] = *p++;
            n = 1 + extra;
        }

        if (o + n > cap) {
            truncated = 1;
            break;
        }
        memcpy(out + o, tmp, (size_t)n);
        o += n;
    }
    out[o] = '\0';
    (void)truncated;
    return 0;
}

/* ---------------- 对象/数组访问 ---------------- */

/* 解码对象键名用于比较；返回 1 匹配, 0 不匹配, -1 格式错误 */
static int key_matches(const char *raw_start, size_t raw_len, const char *key)
{
    char kbuf[128];
    if (raw_len >= sizeof(kbuf)) return 0; /* 正常协议键名都很短, 超长不可能是目标键 */
    if (decode_string_content(raw_start, raw_len, kbuf, (int)sizeof(kbuf)) != 0) return -1;
    return strcmp(kbuf, key) == 0 ? 1 : 0;
}

/* 扫描对象/数组直接成员，遇到目标 key 返回值 span */
int json_object_get(const char *obj, size_t obj_len, const char *key, json_val_t *out)
{
    if (!obj || !key || obj_len == 0) return -1;
    const char *p = obj;
    const char *end = obj + obj_len;
    skip_ws(&p, end);
    if (p >= end || *p != '{') return -1;
    p++;
    skip_ws(&p, end);
    if (p < end && *p == '}') return 0;
    json_val_t match;
    int found = 0;
    for (;;) {
        skip_ws(&p, end);
        if (p >= end || *p != '"') return -1;
        const char *key_open = p;
        if (scan_string(&p, end) != 0) return -1;
        /* key_open 指向 '"', 内容范围: key_open+1 .. p-1 */
        const char *raw_key = key_open + 1;
        size_t raw_key_len = (size_t)((p - 1) - raw_key);
        skip_ws(&p, end);
        if (p >= end || *p != ':') return -1;
        p++;
        skip_ws(&p, end);
        if (p >= end) return -1;
        const char *val_start = p;
        json_type_t t = value_type(p, end);
        if (scan_value(&p, end, 1) != 0) return -1;
        const char *val_end = p;
        if (!found) {
            int m = key_matches(raw_key, raw_key_len, key);
            if (m < 0) return -1;
            if (m == 1) {
                match.start = val_start;
                match.len = (size_t)(val_end - val_start);
                match.type = t;
                found = 1;
            }
        }
        skip_ws(&p, end);
        if (p >= end) return -1;
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '}') {
            /* 完整校验对象后再返回值, 避免畸形/截断 JSON 被当作有效消息处理 */
            if (found) {
                if (out) *out = match;
                return 1;
            }
            return 0;
        }
        return -1;
    }
}

int json_find_key_recursive(const char *json, size_t len, const char *key,
                            json_val_t *out, int max_depth)
{
    if (!json || !key || !out) return -1;
    json_val_t root;
    if (json_parse_value(json, len, &root) != 0) return -1;
    if (max_depth <= 0) max_depth = 1;
    if (max_depth > JSON_MAX_DEPTH) max_depth = JSON_MAX_DEPTH;

    /* 迭代式深度优先搜索, 显式栈避免深递归 */
    typedef struct { const char *start; size_t len; int depth; } frame_t;
    frame_t stack[JSON_MAX_DEPTH + 2];
    int sp = 0;

    /* 根若是对象, 先查直接成员? 这里统一在遍历对象成员时匹配 */
    int direct = (root.type == JSON_OBJECT) ? json_object_get(root.start, root.len, key, out) : 0;
    if (direct == 1) return 1;
    if (direct < 0) return -1;

    if (root.type == JSON_OBJECT || root.type == JSON_ARRAY) {
        stack[sp].start = root.start;
        stack[sp].len = root.len;
        stack[sp].depth = 1;
        sp++;
    }

    while (sp > 0) {
        frame_t fr = stack[--sp];
        if (fr.depth > max_depth) continue;
        const char *p = fr.start;
        const char *end = fr.start + fr.len;
        if (fr.start >= end) continue;
        if (*p == '{') {
            p++;
            skip_ws(&p, end);
            if (p < end && *p == '}') continue;
            for (;;) {
                skip_ws(&p, end);
                if (p >= end || *p != '"') return -1;
                const char *key_open = p;
                if (scan_string(&p, end) != 0) return -1;
                const char *raw_key = key_open + 1;
                size_t raw_key_len = (size_t)((p - 1) - raw_key);
                skip_ws(&p, end);
                if (p >= end || *p != ':') return -1;
                p++;
                skip_ws(&p, end);
                if (p >= end) return -1;
                const char *vs = p;
                json_type_t t = value_type(p, end);
                if (scan_value(&p, end, 1) != 0) return -1;
                const char *ve = p;
                int m = key_matches(raw_key, raw_key_len, key);
                if (m < 0) return -1;
                if (m == 1) {
                    out->start = vs;
                    out->len = (size_t)(ve - vs);
                    out->type = t;
                    return 1;
                }
                if (t == JSON_OBJECT || t == JSON_ARRAY) {
                    if (fr.depth + 1 <= max_depth && sp < (int)(sizeof(stack) / sizeof(stack[0]))) {
                        stack[sp].start = vs;
                        stack[sp].len = (size_t)(ve - vs);
                        stack[sp].depth = fr.depth + 1;
                        sp++;
                    }
                }
                skip_ws(&p, end);
                if (p >= end) return -1;
                if (*p == ',') { p++; continue; }
                if (*p == '}') break;
                return -1;
            }
        } else if (*p == '[') {
            p++;
            skip_ws(&p, end);
            if (p < end && *p == ']') continue;
            for (;;) {
                skip_ws(&p, end);
                if (p >= end) return -1;
                const char *vs = p;
                json_type_t t = value_type(p, end);
                if (scan_value(&p, end, 1) != 0) return -1;
                const char *ve = p;
                if (t == JSON_OBJECT || t == JSON_ARRAY) {
                    if (fr.depth + 1 <= max_depth && sp < (int)(sizeof(stack) / sizeof(stack[0]))) {
                        stack[sp].start = vs;
                        stack[sp].len = (size_t)(ve - vs);
                        stack[sp].depth = fr.depth + 1;
                        sp++;
                    }
                }
                skip_ws(&p, end);
                if (p >= end) return -1;
                if (*p == ',') { p++; continue; }
                if (*p == ']') break;
                return -1;
            }
        }
    }
    return 0;
}

int json_val_to_str(const json_val_t *v, char *out, int out_size)
{
    if (!out || out_size <= 0) return -1;
    out[0] = '\0';
    if (!v) return -1;
    if (v->type != JSON_STRING) return 0;
    if (v->len < 2 || v->start[0] != '"') return -1;
    /* 值 span 已在解析时验证, 这里解码内容部分 */
    if (decode_string_content(v->start + 1, v->len - 2, out, out_size) != 0) {
        out[0] = '\0';
        return -1;
    }
    return 1;
}

int json_val_to_int64(const json_val_t *v, int64_t *out)
{
    if (!v || !out) return -1;
    if (v->type != JSON_NUMBER) return 0;
    const char *p = v->start;
    const char *end = v->start + v->len;
    int neg = 0;
    if (p < end && *p == '-') { neg = 1; p++; }
    if (p >= end) return -1;
    uint64_t acc = 0;
    uint64_t limit = neg ? (1ULL << 63) : ((1ULL << 63) - 1ULL);
    int digits = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        unsigned d = (unsigned)(*p - '0');
        if (acc > (limit - d) / 10ULL) return -1; /* 溢出 */
        acc = acc * 10ULL + d;
        digits++;
        p++;
    }
    if (digits == 0) return -1;
    /* 不接受小数/指数形式作为整数 */
    if (p != end) return 0;
    if (neg) {
        if (acc == (1ULL << 63)) *out = INT64_MIN;
        else *out = -(int64_t)acc;
    } else {
        *out = (int64_t)acc;
    }
    return 1;
}

int json_object_get_str(const char *obj, size_t obj_len, const char *key,
                        char *out, int out_size)
{
    json_val_t v;
    int r = json_object_get(obj, obj_len, key, &v);
    if (r != 1) {
        if (out && out_size > 0) out[0] = '\0';
        return r;
    }
    return json_val_to_str(&v, out, out_size);
}

int json_object_get_int64(const char *obj, size_t obj_len, const char *key, int64_t *out)
{
    json_val_t v;
    int r = json_object_get(obj, obj_len, key, &v);
    if (r != 1) return r;
    return json_val_to_int64(&v, out);
}

int json_array_get(const char *arr, size_t arr_len, int index, json_val_t *out)
{
    if (!arr || arr_len == 0 || index < 0) return -1;
    const char *p = arr;
    const char *end = arr + arr_len;
    skip_ws(&p, end);
    if (p >= end || *p != '[') return -1;
    p++;
    skip_ws(&p, end);
    if (p < end && *p == ']') return 0;
    int i = 0;
    for (;;) {
        skip_ws(&p, end);
        if (p >= end) return -1;
        const char *vs = p;
        json_type_t t = value_type(p, end);
        if (scan_value(&p, end, 1) != 0) return -1;
        const char *ve = p;
        if (i == index) {
            if (out) {
                out->start = vs;
                out->len = (size_t)(ve - vs);
                out->type = t;
            }
            return 1;
        }
        i++;
        skip_ws(&p, end);
        if (p >= end) return -1;
        if (*p == ',') { p++; continue; }
        if (*p == ']') return 0;
        return -1;
    }
}

/* ---------------- 转义 ---------------- */

int json_escape_into(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return -1;
    if (!src) src = "";
    size_t o = 0;
    int truncated = 0;
    const unsigned char *p = (const unsigned char *)src;

    while (*p) {
        unsigned char c = *p;
        const char *enc = NULL;
        char ubuf[8];
        size_t elen = 0;
        if (c == '"' || c == '\\') {
            ubuf[0] = '\\'; ubuf[1] = (char)c; elen = 2; enc = ubuf;
        } else if (c == '\b') { ubuf[0] = '\\'; ubuf[1] = 'b'; elen = 2; enc = ubuf; }
        else if (c == '\f') { ubuf[0] = '\\'; ubuf[1] = 'f'; elen = 2; enc = ubuf; }
        else if (c == '\n') { ubuf[0] = '\\'; ubuf[1] = 'n'; elen = 2; enc = ubuf; }
        else if (c == '\r') { ubuf[0] = '\\'; ubuf[1] = 'r'; elen = 2; enc = ubuf; }
        else if (c == '\t') { ubuf[0] = '\\'; ubuf[1] = 't'; elen = 2; enc = ubuf; }
        else if (c < 0x20) {
            static const char hex[] = "0123456789abcdef";
            ubuf[0] = '\\'; ubuf[1] = 'u'; ubuf[2] = '0'; ubuf[3] = '0';
            ubuf[4] = hex[(c >> 4) & 0xF];
            ubuf[5] = hex[c & 0xF];
            elen = 6; enc = ubuf;
        } else if (c < 0x80) {
            ubuf[0] = (char)c; elen = 1; enc = ubuf;
        } else {
            /* 多字节 UTF-8: 按完整序列处理, 避免截断出非法 UTF-8 */
            size_t n = 1;
            if ((c & 0xE0) == 0xC0) n = 2;
            else if ((c & 0xF0) == 0xE0) n = 3;
            else if ((c & 0xF8) == 0xF0) n = 4;
            size_t avail = 1;
            while (avail < n && p[avail] != 0) avail++;
            if (avail < n) {
                truncated = 1;
                break;
            }
            if (o + n > cap - 1) {
                truncated = 1;
                break;
            }
            memcpy(dst + o, p, n);
            o += n;
            p += n;
            continue;
        }

        if (o + elen > cap - 1) {
            truncated = 1;
            break;
        }
        memcpy(dst + o, enc, elen);
        o += elen;
        p++;
    }
    dst[o] = '\0';
    return truncated ? 1 : 0;
}
