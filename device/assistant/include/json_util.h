/**
 * @file json_util.h
 * @brief 零分配、长度受限的 JSON 解析/转义工具
 *
 * 设计目标（面向 56MB 嵌入设备）:
 *  - 不依赖 malloc, 不依赖 cJSON, 不要求输入以 '\0' 结尾
 *  - 所有扫描都受 json_len 约束, 正确处理字符串与转义, 不会把字符串中的
 *    '"' '{' '}' '[' ']' 当作结构符号
 *  - 有最大嵌套深度限制, 防止恶意/异常深层 JSON 导致栈溢出
 *  - 对象成员查找只匹配直接成员, 不会误命中嵌套对象或字符串内容里的同名键
 */
#ifndef JSON_UTIL_H
#define JSON_UTIL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define JSON_MAX_DEPTH 24

typedef enum {
    JSON_INVALID = 0,
    JSON_NULL,
    JSON_BOOL,
    JSON_NUMBER,
    JSON_STRING,
    JSON_OBJECT,
    JSON_ARRAY
} json_type_t;

/* 指向原始 JSON 中的一个完整值（字符串包含两端引号） */
typedef struct {
    const char *start;
    size_t len;
    json_type_t type;
} json_val_t;

/**
 * 解析 buf 开头的第一个 JSON 值, 结果范围写入 *out。
 * 不要求 buf 以 '\0' 结尾; 值之后的尾随字节会被忽略。
 * @return 0 成功, -1 格式错误/被截断/超过 JSON_MAX_DEPTH
 */
int json_parse_value(const char *json, size_t len, json_val_t *out);

/**
 * 在对象 obj 的直接成员中查找 key。
 * obj 应指向 '{' 开头、长度为 obj_len 的对象（可包含尾随数据）。
 * @return 1 找到并写入 *out; 0 未找到; -1 对象格式错误
 */
int json_object_get(const char *obj, size_t obj_len, const char *key, json_val_t *out);

/**
 * 递归查找 key（对象成员/数组元素内），深度上限 max_depth。
 * 仅用于结构不完全固定的响应（如 OTA），一般协议解析应使用 json_object_get。
 * @return 1 找到; 0 未找到; -1 格式错误
 */
int json_find_key_recursive(const char *json, size_t len, const char *key,
                            json_val_t *out, int max_depth);

/**
 * 取对象直接成员字符串并解码为 UTF-8（处理转义与 \uXXXX）。
 * 输出始终保证 '\0' 结尾; 超长时在合法 UTF-8 边界截断。
 * @return 1 成功; 0 未找到或不是字符串; -1 格式错误
 */
int json_object_get_str(const char *obj, size_t obj_len, const char *key,
                        char *out, int out_size);

/**
 * 取对象直接成员整数（int64）。数字不要求以 '\0' 结尾, 有溢出检查。
 * @return 1 成功; 0 未找到/类型不符; -1 格式错误或溢出
 */
int json_object_get_int64(const char *obj, size_t obj_len, const char *key, int64_t *out);

/**
 * 取数组第 index 个元素（从 0 开始）。
 * @return 1 成功; 0 越界; -1 格式错误
 */
int json_array_get(const char *arr, size_t arr_len, int index, json_val_t *out);

/**
 * 值转换辅助。
 * json_val_to_str: 1 成功; 0 类型不符; -1 格式错误
 * json_val_to_int64: 1 成功; 0 类型不符; -1 格式错误/溢出
 */
int json_val_to_str(const json_val_t *v, char *out, int out_size);
int json_val_to_int64(const json_val_t *v, int64_t *out);

/**
 * 把 src 转义成可放入 JSON 双引号内的内容（不含首尾引号）。
 * 会转义 " \ 与控制字符(<0x20), 非 ASCII UTF-8 原样保留。
 * 容量不足时在完整字符/完整转义序列边界截断, 输出始终合法且 '\0' 结尾。
 * @return 0 完整写入; 1 因容量截断; -1 参数错误
 */
int json_escape_into(char *dst, size_t cap, const char *src);

#ifdef __cplusplus
}
#endif

#endif /* JSON_UTIL_H */
