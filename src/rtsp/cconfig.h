/*
 * cconfig — 极简 YAML 子集解析（C 侧，P1 引入）
 *
 * 只支持 config.example.yaml 中 C 守护进程需要的部分：
 *   - 2 空格缩进的嵌套 mapping（最多 4 层）
 *   - key: value 标量（字符串/整数/浮点）
 *   - 注释（行首 # 与 " #" 行尾）
 * 不支持：列表、多行、锚点、引号转义（config 约定不使用）。
 *
 * 值以点分键存储：cameras.rgb.v4l2_by_id -> "/dev/v4l/by-id/..."
 * 与 Python 侧 yaml.safe_load 的对应关系由 tests/test_cconfig.py 保证。
 */
#ifndef PETREL_CCONFIG_H
#define PETREL_CCONFIG_H

typedef struct cconfig cconfig_t;

/* 加载失败返回 NULL（stderr 已打印原因） */
cconfig_t *cconfig_load(const char *path);
void       cconfig_free(cconfig_t *c);

/* 不存在返回 def（def 可为 NULL） */
const char *cconfig_get(const cconfig_t *c, const char *key, const char *def);
long        cconfig_geti(const cconfig_t *c, const char *key, long def);
double      cconfig_getd(const cconfig_t *c, const char *key, double def);

/*
 * 前缀遍历：对每个以 prefix. 开头的键调用 cb(prefix 后的键, 值, user)。
 * 用于 cameras.<cam>.controls.<name> 这类"键名动态"的配置段
 * （2026-12-06：exposure_auto_priority 等控制项）。返回遍历到的条数。
 */
int cconfig_foreach_prefix(const cconfig_t *c, const char *prefix,
                           void (*cb)(const char *subkey, const char *val, void *user),
                           void *user);

#endif
