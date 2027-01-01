#include "osz_test.h"
#include "shell.h"
#include "string.h"

/* ============================================================================
 * 板级手动入口：产品形态镜像里的 `test` 命令
 *
 *   OSZ$ test                    列出全部用例（名字 + 标签 + 预算）
 *   OSZ$ test task.current_identity   只跑这一条，输出与 autorun 同一套行协议
 *
 * 存在的意义：现场定位时不用插拔镜像、不用重编，直接在产品形态镜像里
 * 单跑一条用例，拿到 FAIL/CRASH 的证据。
 * ========================================================================= */

#define TC_CMD_MAX_ARG  4

STATIC void tc_cmd_list(void)
{
    uint32_t total = tc_case_total();

    printf("[SZTEST] list total=%u\n", total);
    for (uint32_t i = 0; i < total; ++i) {
        const osz_test_case_t *c = tc_case_at(i);
        if (c == NULL) {
            continue;
        }
        printf("  %s.%s tags=%#x cost=%u\n", c->suite, c->name, c->tags, c->cost);
    }
}

STATIC void tc_cmd_handler(uint32_t argc, int8_t *argv[])
{
    /*
     * argc 是**命令名之外**的参数个数，argv[0] 就是第一个参数。
     * 判据来自 shell.c 的 parse 阶段：它从命令名之后开始逐段计数，命令名
     * 本身不计入；实测 `err` 无参进来是 0，`err foo` 是 1。
     *
     * 这里原先按"argc 含命令名"写（argc<=1 列列表、取 argv[1]），板上表现
     * 是 `test err.slot_on_target` 永远只打印用例列表、单跑用例根本不可用，
     * 而开机会联调一切正常 —— 因为没人真的敲过这个命令。
     */
    if (argc == 0) {
        tc_cmd_list();
        return;
    }
    if ((argv == NULL) || (argv[0] == NULL)) {
        tc_cmd_list();
        return;
    }
    if (strncmp((VOID *)argv[0], (VOID *)"list", 8) == 0) {
        tc_cmd_list();
        return;
    }
    (void)tc_run_one((const char *)argv[0]);
}

REGISTER_STATIC_CMD(test, (CMD_CALLBACK_FUNC)tc_cmd_handler, TC_CMD_MAX_ARG)
