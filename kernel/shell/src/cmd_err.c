/*
 * shell `err` / `err_clear` 命令（S1.5）
 *
 * 错误底座只有"能被看见"才算闭环。槽位在 RAM 里躺着，没有读出来的手段，
 * 现场就只能靠 JTAG —— 这正是本命令要解决的事。
 *
 * 输出一层就够：每个非空槽一行，
 *   `[owner] first=0xNNNNNNNN SS::CODE last=0xNNNNNNNN count=N`
 * 排障第一眼要的是"哪个执行体、最早出的什么错、最近一次什么错、几次"。
 * 数值嵌入 `SS::CODE` 的人类可读形式（子表号 + 子系统名）是刻意的：裸数值
 * 跨配置不可读，而这也是 S1.1 坚持"子系统号固定、不按 #ifdef 顺序分配"的原因。
 *
 * 为什么单独成一个 TU 而不是塞进 shell.c：shell.c 已经 650+ 行，继续往里加
 * 只会让它更难维护；命令注册走 `.osz_cmd` 段，放哪个 TU 都能被发现。
 *
 * 为什么渲染和打印分开（shell_err_render_slot 把一行写进调用者缓冲区）：
 * 打印走 UART，板上无法在用例里回读。若把格式化与打印焊死，"输出对不对"
 * 就永远只能靠人眼看 —— 而人眼看的结果不会被门禁记住。拆开后用例可以逐字
 * 断言格式，打印退化成一次 printf("%s")。
 */

#include "shell.h"
#include "err.h"
#include "printf.h"

/* 最宽的一行：`[11] first=0x00000000 SORTLINK::65535 last=0x00000000 SORTLINK::65535 count=4294967295 (saturated)\n`
 * 约 105 字节，留 128 给未来补充字段。 */
#define SHELL_ERR_LINE_SIZE     128

/* ------------------------------------------------------------------------- */
/* 子系统号 -> 名字                                                           */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint32_t     ss;
    const char  *name;
} inner_ss_name_t;

/*
 * 这张表和 err.h 的 OSZ_SS_* 一一对应。故意写成显式表而不是宏拼接：
 * 表格能一眼比对"编号表有没有漏掉谁"，而宏拼接没法阅读。
 */
STATIC const inner_ss_name_t g_ss_names[] = {
    { OSZ_SS_OBJECT,    "OBJECT"    },
    { OSZ_SS_MEM,       "MEM"       },
    { OSZ_SS_SEM,       "SEM"       },
    { OSZ_SS_MTX,       "MTX"       },
    { OSZ_SS_TASK,      "TASK"      },
    { OSZ_SS_EVENT,     "EVENT"     },
    { OSZ_SS_SORTLINK,  "SORTLINK"  },
    { OSZ_SS_PRI_QUEUE, "PRI_QUEUE" },
    { OSZ_SS_TIMER,     "TIMER"     },
    { OSZ_SS_SWT,       "SWT"       },
    { OSZ_SS_SHELL,     "SHELL"     },
    { OSZ_SS_DFX,       "DFX"       },
    { OSZ_SS_ERR,       "ERR"       },
    { OSZ_SS_STARTUP,   "STARTUP"   },
    { OSZ_SS_HOOK,      "HOOK"      },
    { OSZ_SS_DRIVER,    "DRIVER"    },
};

STATIC const char *inner_ss_name(uint32_t ss)
{
    for (UINT32 i = 0; i < sizeof(g_ss_names) / sizeof(g_ss_names[0]); ++i) {
        if (g_ss_names[i].ss == ss) {
            return g_ss_names[i].name;
        }
    }
    /* 不认识不等于错：新版本模块可能加了子系统号，旧 shell 照实显示数值 */
    return "UNKNOWN";
}

STATIC const char *inner_owner_name(INT32 owner)
{
    static CHAR name_buf[12];

    if (owner == OSZ_ERR_SYS) {
        return "sys";
    }
    if (owner == OSZ_ERR_ISR) {
        return "isr";
    }
    /* 任务槽：按 tid 显示。这里手动转十进制，避免为了一处格式化再依赖 %d */
    if (owner >= 0 && owner < OSZ_CFG_TASK_LIMIT) {
        UINT32 v = (UINT32)owner;
        UINT32 i = sizeof(name_buf) - 1;

        name_buf[i] = '\0';
        do {
            name_buf[--i] = (CHAR)('0' + (v % 10u));
            v /= 10u;
        } while (v != 0u);
        return &name_buf[i];
    }
    return "?";
}

/* ------------------------------------------------------------------------- */
/* 渲染（可断言的一行）                                                       */
/* ------------------------------------------------------------------------- */

UINT32 shell_err_render_slot(INT32 owner, CHAR *buf, UINT32 size)
{
    if ((buf == NULL) || (size == 0u)) {
        return 0;
    }
    buf[0] = '\0';

    const osz_err_slot_t *slot = osz_err_slot(owner);

    /* 空槽不产出行：绝大多数系统正常运行时槽是空的，逐个打会把有价值的
     * 输出淹掉。返回 0 就是"这一行没有"，与"渲染失败"同一个出口，
     * 调用方按 skipped 处理即可。 */
    if ((slot == NULL) || osz_err_slot_is_empty(slot)) {
        return 0;
    }

    int n = snprintf(buf, size,
                     "[%s] first=0x%08x %s::%u last=0x%08x %s::%u count=%u%s\n",
                     inner_owner_name(owner),
                     slot->first_err,
                     inner_ss_name(OSZ_E_SS(slot->first_err)),
                     (UINT32)OSZ_E_CODE(slot->first_err),
                     slot->last_err,
                     inner_ss_name(OSZ_E_SS(slot->last_err)),
                     (UINT32)OSZ_E_CODE(slot->last_err),
                     slot->count,
                     (slot->count == UINT32_MAX) ? " (saturated)" : "");

    if (n < 0) {
        buf[0] = '\0';
        return 0;
    }
    /* snprintf 返回的是"本来想写多少"，被截断时按实际写入量返回 */
    if ((UINT32)n >= size) {
        return size - 1u;
    }
    return (UINT32)n;
}

/* ------------------------------------------------------------------------- */
/* 命令实现                                                                   */
/* ------------------------------------------------------------------------- */

STATIC VOID inner_cmd_err(UINT32 argc, CHAR *argv[])
{
    (void)argv;

    /*
     * argc 是**命令名之外**的参数个数（见 shell.c 的 parse 阶段：从名字之后
     * 开始逐段计数），所以裸 `err` 是 0，`err foo` 是 1。
     */
    if (argc > 0) {
        /* 只支持无参形式；带参时明确拒绝，而不是静默忽略成"打印全部" */
        printf("usage: err           # dump all non-empty error slots\n");
        printf("       err_clear     # clear all slots\n");
        return;
    }

    /*
     * "全空"这个事实必须显式说出来：否则用户分不清"没有错误"和"命令没生效"。
     */
    CHAR line[SHELL_ERR_LINE_SIZE];
    UINT32 shown = 0;
    UINT32 total_count = 0;

    for (INT32 i = 0; i < OSZ_ERR_SLOTS; ++i) {
        if (shell_err_render_slot(i, line, sizeof(line)) == 0u) {
            continue;
        }
        printf("%s", line);
        shown++;
        total_count += osz_err_slot(i)->count;
    }

    if (shown == 0u) {
        printf("no errors recorded\n");
    } else {
        printf("total: %u slot(s), %u report(s)\n", shown, total_count);
    }
}

STATIC VOID inner_cmd_err_clear(UINT32 argc, CHAR *argv[])
{
    (void)argc;
    (void)argv;

    osz_err_clear_all();
    printf("all error slots cleared\n");
}

/*
 * 两个命令分别注册：`err` 读、`err_clear` 写。
 *
 * 为什么不把 clear 做成 `err clear` 子命令：当前 shell 的命令分发是"按名字
 * 精确匹配 + 固定 argc"，没有子命令概念，硬做子命令要改 shell.c 的分发逻辑。
 * 拆成两个顶层命令零改动、行为也更明确。
 */
REGISTER_STATIC_CMD(err, inner_cmd_err, 1)
REGISTER_STATIC_CMD(err_clear, inner_cmd_err_clear, 1)
