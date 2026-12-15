/**
 * Host 端单元测试: json_util.c（零分配长度受限 JSON 解析/转义）
 * 编译示例:
 *   zig cc -std=c99 -Wall -Wextra -Werror -I../include -o test_json_util test_json_util.c ../src/json_util.c
 */
#include "json_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;
static int g_case = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL case %d (%s:%d): %s\n", g_case, __FILE__, __LINE__, #cond); \
        g_fail++; \
    } \
} while (0)

/* 复制为不带 '\0' 结尾的精确长度缓冲区, 用于验证解析器不越界依赖 NUL */
static char *copy_exact(const char *s, size_t *out_len)
{
    size_t n = strlen(s);
    char *p = (char *)malloc(n ? n : 1);
    if (n) memcpy(p, s, n);
    if (out_len) *out_len = n;
    return p;
}

static void case_basic(void)
{
    g_case++;
    const char *j = "{\"type\":\"tts\",\"state\":\"start\",\"id\":12345,\"text\":\"hello\"}";
    size_t n;
    char *buf = copy_exact(j, &n);
    char out[64];
    int64_t iv = 0;

    CHECK(json_object_get_str(buf, n, "type", out, sizeof(out)) == 1);
    CHECK(strcmp(out, "tts") == 0);
    CHECK(json_object_get_str(buf, n, "state", out, sizeof(out)) == 1);
    CHECK(strcmp(out, "start") == 0);
    CHECK(json_object_get_int64(buf, n, "id", &iv) == 1 && iv == 12345);
    CHECK(json_object_get_str(buf, n, "text", out, sizeof(out)) == 1);
    CHECK(strcmp(out, "hello") == 0);
    CHECK(json_object_get_str(buf, n, "missing", out, sizeof(out)) == 0);
    CHECK(out[0] == '\0');
    CHECK(json_object_get_int64(buf, n, "missing", &iv) == 0);
    free(buf);
}

static void case_no_key_collision(void)
{
    g_case++;
    /* 字符串值里出现 "\"id\":999" 不能命中; 嵌套对象里的同名键也不能命中顶层查询 */
    const char *j = "{\"text\":\"fake \\\"id\\\":999 and \\\"name\\\":\\\"evil\\\"\","
                    "\"nested\":{\"id\":777,\"name\":\"inner\"},"
                    "\"id\":42,\"name\":\"outer\"}";
    size_t n;
    char *buf = copy_exact(j, &n);
    int64_t id = 0;
    char name[32];

    CHECK(json_object_get_int64(buf, n, "id", &id) == 1 && id == 42);
    CHECK(json_object_get_str(buf, n, "name", name, sizeof(name)) == 1);
    CHECK(strcmp(name, "outer") == 0);

    json_val_t nested;
    CHECK(json_object_get(buf, n, "nested", &nested) == 1 && nested.type == JSON_OBJECT);
    CHECK(json_object_get_int64(nested.start, nested.len, "id", &id) == 1 && id == 777);
    CHECK(json_object_get_str(nested.start, nested.len, "name", name, sizeof(name)) == 1);
    CHECK(strcmp(name, "inner") == 0);
    free(buf);
}

static void case_braces_in_strings(void)
{
    g_case++;
    /* 旧实现的括号深度匹配会被字符串里的 } ] 破坏 */
    const char *j = "{\"type\":\"mcp\",\"payload\":{\"id\":7,\"method\":\"tools/call\","
                    "\"params\":{\"name\":\"self.test\",\"arguments\":{\"text\":\"a } b ] c \\\" } {\",\"n\":3}}}}";
    size_t n;
    char *buf = copy_exact(j, &n);
    json_val_t payload, params, args, item;
    char s[128];

    CHECK(json_object_get(buf, n, "payload", &payload) == 1 && payload.type == JSON_OBJECT);
    CHECK(json_object_get_str(payload.start, payload.len, "method", s, sizeof(s)) == 1);
    CHECK(strcmp(s, "tools/call") == 0);
    CHECK(json_object_get(payload.start, payload.len, "params", &params) == 1 && params.type == JSON_OBJECT);
    CHECK(json_object_get_str(params.start, params.len, "name", s, sizeof(s)) == 1);
    CHECK(strcmp(s, "self.test") == 0);
    CHECK(json_object_get(params.start, params.len, "arguments", &args) == 1 && args.type == JSON_OBJECT);
    CHECK(json_object_get_str(args.start, args.len, "text", s, sizeof(s)) == 1);
    CHECK(strcmp(s, "a } b ] c \" } {") == 0);
    CHECK(json_object_get(args.start, args.len, "n", &item) == 1 && item.type == JSON_NUMBER);
    free(buf);
}

static void case_escapes_unicode(void)
{
    g_case++;
    const char *j = "{\"s\":\"line1\\nline2\\t\\\"q\\\"\\\\ \\/ \\u4e2d\\u6587 \\uD83D\\uDE00\"}";
    size_t n;
    char *buf = copy_exact(j, &n);
    char out[128];
    CHECK(json_object_get_str(buf, n, "s", out, sizeof(out)) == 1);
    const char *expect = "line1\nline2\t\"q\"\\ / 中文 \xF0\x9F\x98\x80";
    if (strcmp(out, expect) != 0) {
        fprintf(stderr, "escapes got: [%s]\n", out);
        CHECK(0);
    }
    /* 缓冲区过小时在完整 UTF-8 字符边界截断且保持 NUL 结尾 */
    char small[16];
    memset(small, 0x5a, sizeof(small));
    CHECK(json_object_get_str(buf, n, "s", small, 12) == 1);
    CHECK(strlen(small) < 12);
    CHECK(small[12] == 0x5a && small[13] == 0x5a); /* 不越界写 */
    /* 截断结果不应留下半个 UTF-8 多字节字符 */
    {
        int o = 0, ok = 1;
        while (small[o] && o < 12) {
            unsigned char c = (unsigned char)small[o];
            int step = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : ((c & 0xF8) == 0xF0) ? 4 : 0;
            if (step == 0 || o + step > (int)strlen(small)) { ok = 0; break; }
            o += step;
        }
        CHECK(ok);
    }
    free(buf);
}

static void case_array_and_iot(void)
{
    g_case++;
    const char *j = "{\"type\":\"iot\",\"commands\":["
                    "{\"name\":\"self.a\",\"parameters\":{\"x\":\"} ]\"}},"
                    "{\"name\":\"self.b\",\"parameters\":{\"y\":2}}]}";
    size_t n;
    char *buf = copy_exact(j, &n);
    json_val_t cmds, item;
    char name[32];

    CHECK(json_object_get(buf, n, "commands", &cmds) == 1 && cmds.type == JSON_ARRAY);
    CHECK(json_array_get(cmds.start, cmds.len, 0, &item) == 1 && item.type == JSON_OBJECT);
    CHECK(json_object_get_str(item.start, item.len, "name", name, sizeof(name)) == 1);
    CHECK(strcmp(name, "self.a") == 0);
    CHECK(json_array_get(cmds.start, cmds.len, 1, &item) == 1 && item.type == JSON_OBJECT);
    CHECK(json_object_get_str(item.start, item.len, "name", name, sizeof(name)) == 1);
    CHECK(strcmp(name, "self.b") == 0);
    CHECK(json_array_get(cmds.start, cmds.len, 2, &item) == 0);
    free(buf);
}

static void case_numbers(void)
{
    g_case++;
    /* 数字紧贴缓冲区末尾且无 NUL, 旧 atoi 会越界读 */
    const char *j = "{\"a\":123,\"b\":-45,\"c\":0,\"d\":9223372036854775807,\"e\":999999999999999999999999}";
    size_t n;
    char *buf = copy_exact(j, &n);
    int64_t v = 0;
    CHECK(json_object_get_int64(buf, n, "a", &v) == 1 && v == 123);
    CHECK(json_object_get_int64(buf, n, "b", &v) == 1 && v == -45);
    CHECK(json_object_get_int64(buf, n, "c", &v) == 1 && v == 0);
    CHECK(json_object_get_int64(buf, n, "d", &v) == 1 && v == INT64_MAX);
    CHECK(json_object_get_int64(buf, n, "e", &v) == -1); /* 溢出拒绝 */
    free(buf);

    /* 非整数 / 浮点 */
    const char *j2 = "{\"x\":1.5,\"y\":\"abc\"}";
    buf = copy_exact(j2, &n);
    CHECK(json_object_get_int64(buf, n, "x", &v) == 0);
    CHECK(json_object_get_int64(buf, n, "y", &v) == 0);
    free(buf);
}

static void case_malformed(void)
{
    g_case++;
    size_t n;
    char out[32];
    int64_t iv;

    const char *truncs[] = {
        "{\"type\":\"tts\"",
        "{\"type\":\"tts",
        "{\"type\":}",
        "{\"type\":\"tts\",}",
        "{\"a\":\"\\u12\"}",
        "{\"a\":01}",
        "{\"a\":[1,2}",
        "not json",
    };
    for (size_t i = 0; i < sizeof(truncs) / sizeof(truncs[0]); i++) {
        char *buf = copy_exact(truncs[i], &n);
        json_val_t v;
        int pr = json_parse_value(buf, n, &v);
        CHECK(pr == -1);
        CHECK(json_object_get_str(buf, n, "type", out, sizeof(out)) != 1);
        CHECK(json_object_get_int64(buf, n, "a", &iv) != 1);
        free(buf);
    }

    /* 空/极短输入 */
    CHECK(json_parse_value("", 0, NULL) == -1);
    json_val_t v;
    CHECK(json_parse_value(NULL, 0, &v) == -1);
    CHECK(json_object_get_str("{}", 2, "x", out, sizeof(out)) == 0);
    CHECK(json_object_get_str("[]", 2, "x", out, sizeof(out)) == -1);
}

static void case_depth_limit(void)
{
    g_case++;
    /* 构造超过 JSON_MAX_DEPTH 的深层嵌套数组 */
    int depth = JSON_MAX_DEPTH + 5;
    size_t cap = (size_t)depth * 2 + 16;
    char *buf = (char *)malloc(cap);
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, cap - pos, "{\"a\":");
    for (int i = 0; i < depth; i++) buf[pos++] = '[';
    buf[pos++] = '1';
    for (int i = 0; i < depth; i++) buf[pos++] = ']';
    buf[pos++] = '}';
    json_val_t v;
    CHECK(json_parse_value(buf, pos, &v) == -1);
    char out[8];
    CHECK(json_object_get_str(buf, pos, "a", out, sizeof(out)) != 1);
    free(buf);
}

static void case_recursive_find(void)
{
    g_case++;
    /* OTA 响应: websocket/activation 可能不在顶层, 且字符串值里有伪键 */
    const char *j = "{\"firmware\":{\"version\":\"1.0\",\"note\":\"\\\"websocket\\\":{\\\"url\\\":\\\"evil\\\"}\"},"
                    "\"data\":{\"websocket\":{\"url\":\"wss://real/ws\",\"token\":\"tok\\\"en\",\"version\":\"2\"},"
                    "\"activation\":{\"code\":\"ABC123\"}}}";
    size_t n;
    char *buf = copy_exact(j, &n);
    json_val_t ws, act;
    char url[64], token[64], code[32];

    CHECK(json_find_key_recursive(buf, n, "websocket", &ws, 8) == 1 && ws.type == JSON_OBJECT);
    CHECK(json_object_get_str(ws.start, ws.len, "url", url, sizeof(url)) == 1);
    CHECK(strcmp(url, "wss://real/ws") == 0);
    CHECK(json_object_get_str(ws.start, ws.len, "token", token, sizeof(token)) == 1);
    CHECK(strcmp(token, "tok\"en") == 0);
    CHECK(json_find_key_recursive(buf, n, "activation", &act, 8) == 1 && act.type == JSON_OBJECT);
    CHECK(json_object_get_str(act.start, act.len, "code", code, sizeof(code)) == 1);
    CHECK(strcmp(code, "ABC123") == 0);
    free(buf);
}

static void case_escape(void)
{
    g_case++;
    char out[256];
    int r = json_escape_into(out, sizeof(out), "he said \"hi\"\\\n\t\x01中文");
    CHECK(r == 0);
    CHECK(strcmp(out, "he said \\\"hi\\\"\\\\\\n\\t\\u0001中文") == 0);

    /* 小缓冲区安全截断且不留下半个转义/半个 UTF-8 */
    for (int cap = 1; cap <= 12; cap++) {
        char guard[24];
        memset(guard, 0x7f, sizeof(guard));
        r = json_escape_into(guard, (size_t)cap, "a\"b\\c\n中文");
        CHECK(r == 0 || r == 1);
        CHECK(strlen(guard) < (size_t)cap);
        /* 容量之后的哨兵字节不能被写 */
        if (cap < (int)sizeof(guard)) CHECK((unsigned char)guard[cap] == 0x7f);
        /* 构造 [{escaped}] 并验证可被本解析器重新解析 */
        char doc[64];
        snprintf(doc, sizeof(doc), "{\"s\":\"%s\"}", guard);
        json_val_t v;
        CHECK(json_parse_value(doc, strlen(doc), &v) == 0);
    }
    CHECK(json_escape_into(NULL, 10, "x") == -1);
    CHECK(json_escape_into(out, 0, "x") == -1);
}

static void case_truncation_sweep(void)
{
    g_case++;
    /* 对完整文档的每个前缀截断(精确长度, 无 NUL)调用所有接口, 均不得把截断 JSON 当作有效 */
    const char *j = "{\"type\":\"mcp\",\"id\":9,\"payload\":{\"method\":\"tools/call\","
                    "\"params\":{\"name\":\"self.x\",\"arguments\":{\"s\":\"a}\\\"b\",\"n\":-12}}},"
                    "\"commands\":[{\"name\":\"c1\"},{\"name\":\"c2\"}]}";
    size_t full = strlen(j);
    char *buf = (char *)malloc(full + 8);
    for (size_t cut = 0; cut <= full; cut++) {
        memcpy(buf, j, cut);
        json_val_t v;
        int pr = json_parse_value(buf, cut, &v);
        char tmp[64];
        int64_t iv;
        if (cut < full) {
            CHECK(pr == -1);
            CHECK(json_object_get_str(buf, cut, "type", tmp, sizeof(tmp)) != 1);
            CHECK(json_object_get_str(buf, cut, "payload", tmp, sizeof(tmp)) != 1);
            CHECK(json_object_get_int64(buf, cut, "id", &iv) != 1);
            CHECK(json_find_key_recursive(buf, cut, "name", &v, 8) != 1);
            CHECK(json_find_key_recursive(buf, cut, "commands", &v, 8) != 1);
        } else {
            CHECK(pr == 0);
            CHECK(json_object_get_str(buf, cut, "type", tmp, sizeof(tmp)) == 1);
            CHECK(strcmp(tmp, "mcp") == 0);
            CHECK(json_object_get_int64(buf, cut, "id", &iv) == 1 && iv == 9);
            CHECK(json_find_key_recursive(buf, cut, "name", &v, 8) == 1);
            CHECK(json_find_key_recursive(buf, cut, "commands", &v, 8) == 1);
        }
    }
    free(buf);
}

static void case_random_inputs(void)
{
    g_case++;
    /* 确定性随机字节模糊测试: 不得崩溃/越界(配合边界哨兵) */
    static const char alphabet[] = "{}[]\":,0123456789-.eEtruefalsn\\/ \t\r\n\x01\xff";
    unsigned int seed = 0x12345678u;
    unsigned char buf[272];
    for (int iter = 0; iter < 5000; iter++) {
        seed = seed * 1103515245u + 12345u;
        size_t len = (seed >> 16) % 255u;
        memset(buf, 0xA5, sizeof(buf));
        for (size_t i = 0; i < len; i++) {
            seed = seed * 1103515245u + 12345u;
            buf[i] = (unsigned char)alphabet[(seed >> 16) % (sizeof(alphabet) - 1)];
        }
        const char *p = (const char *)buf;
        json_val_t v;
        (void)json_parse_value(p, len, &v);
        char out[64];
        (void)json_object_get_str(p, len, "type", out, sizeof(out));
        (void)json_object_get_str(p, len, "name", out, sizeof(out));
        int64_t iv;
        (void)json_object_get_int64(p, len, "id", &iv);
        (void)json_find_key_recursive(p, len, "websocket", &v, 8);
        (void)json_array_get(p, len, 0, &v);
        /* 尾部哨兵未被改写 */
        CHECK(buf[260] == 0xA5 && buf[271] == 0xA5);
    }
}

int main(void)
{
    case_basic();
    case_no_key_collision();
    case_braces_in_strings();
    case_escapes_unicode();
    case_array_and_iot();
    case_numbers();
    case_malformed();
    case_depth_limit();
    case_recursive_find();
    case_escape();
    case_truncation_sweep();
    case_random_inputs();

    if (g_fail == 0) {
        printf("ALL %d CASES PASSED\n", g_case);
        return 0;
    }
    fprintf(stderr, "%d FAILURES across %d cases\n", g_fail, g_case);
    return 1;
}
