#!/usr/bin/env bash
#
# check.sh - OSZ 唯一门禁入口：一条命令跑完宿主单测 + 板上系统级测试。
#
#   ./construct/check.sh                  # 构建 + 跑 gtest + 跑 systest(qemu)
#   ./construct/check.sh --no-build       # 只跑，用已有产物
#   ./construct/check.sh --gtest          # 只跑宿主单测
#   ./construct/check.sh --systest        # 只跑板上系统级测试
#   ./construct/check.sh --backend sim    # 换后端（默认 qemu）
#   ./construct/check.sh --module dlink   # 透传给 gtest，只跑指定模块
#   ./construct/check.sh --no-layer       # 跳过分层静态检查（仅供本地快速迭代）
#
# 为什么要有这个脚本：
#   重构阶段每完成一个切片都要判一次红绿，而环境（交叉工具链 / QEMU / cmake）
#   原先依赖调用方手工 `source env.sh` 并手工拼 ELF 路径。任何一步漏掉，
#   结果就不可信。这里把四件事固化下来：
#     1) 分层红线前置：结构性约束（schedule/ 不得 include task.h）先查，
#        避免"在已破的约束上还能绿"；
#     2) 环境自解析：不要求调用方先 source，找不到就明确报错而不是静默降级；
#     3) ELF 路径自发现：不再让人照抄 build-test/ 下的深层路径；
#     4) 退出码聚合：任一环节失败即非零，可直接作为 CI / 合入门禁。
#
# 退出码：0 全绿；1 有用例失败；2 环境或构建问题。

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(dirname "${SCRIPT_DIR}")"
cd "${PROJECT_ROOT}" || exit 2

# ---- 参数 ------------------------------------------------------------------
DO_BUILD=1
RUN_GTEST=1
RUN_SYSTEST=1
RUN_LAYER=1
BACKEND="qemu"
GTEST_ARGS=()

usage() {
    sed -n '2,24p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
    exit 0
}

while [ $# -gt 0 ]; do
    case "$1" in
        --no-build)      DO_BUILD=0 ;;
        --build)         DO_BUILD=1 ;;
        --no-layer)      RUN_LAYER=0 ;;
        --gtest)         RUN_GTEST=1; RUN_SYSTEST=0 ;;
        --systest)       RUN_GTEST=0; RUN_SYSTEST=1 ;;
        --backend)       BACKEND="${2:?--backend 需要参数}"; shift ;;
        --backend=*)     BACKEND="${1#*=}" ;;
        --module)        GTEST_ARGS+=(--module "${2:?--module 需要参数}"); shift ;;
        --module=*)      GTEST_ARGS+=(--module "${1#*=}") ;;
        -h|--help)       usage ;;
        *) echo "未知参数: $1（--help 查看用法）" >&2; exit 2 ;;
    esac
    shift
done

case "${BACKEND}" in
    qemu|sim) ;;
    *) echo "Error: --backend 只支持 qemu / sim，收到 ${BACKEND}" >&2; exit 2 ;;
esac

# ---- 环境自解析 ------------------------------------------------------------
# 顺序：已导出的环境 -> 仓库内 tools/ 软链 -> 宿主约定目录。
# 只在“都没找到”时报错，不做静默降级——降级会让失败原因变得难以判断。
ENV_SCRIPTS=(
    "${OSZ_ENV_SCRIPT:-}"
    "/workspaces/toolchain/osz/env.sh"
    "/workspaces/toolchain/zos/env.sh"
)

resolve_env() {
    if [ -n "${OSZ_CROSS_ROOT:-}" ] && [ -n "${QEMU_PATH:-}" ] &&
       command -v cmake >/dev/null 2>&1 && command -v riscv-none-elf-gcc >/dev/null 2>&1; then
        echo "[env] 沿用已导出的环境（OSZ_CROSS_ROOT=${OSZ_CROSS_ROOT}）"
        return 0
    fi

    local s
    for s in "${ENV_SCRIPTS[@]}"; do
        [ -n "${s}" ] || continue
        if [ -f "${s}" ]; then
            # shellcheck disable=SC1090
            . "${s}"
            echo "[env] 已加载 ${s}"
            return 0
        fi
    done

    # 退路：仓库内软链（link-repo.sh 建立，git 不跟踪）
    if [ -d "${PROJECT_ROOT}/tools/toolchain" ]; then
        export OSZ_CROSS_ROOT="${PROJECT_ROOT}/tools/toolchain"
        export OSZ_CROSS_PREFIX="${OSZ_CROSS_PREFIX:-riscv-none-elf}"
        export QEMU_PATH="${PROJECT_ROOT}/tools/qemu"
        export PATH="${OSZ_CROSS_ROOT}/bin:${PATH}"
        echo "[env] 使用仓库内 tools/ 软链"
        if command -v cmake >/dev/null 2>&1; then
            return 0
        fi
    fi

    cat >&2 <<'EOF'
Error: 解析不到构建环境。已尝试：
  1) 当前 shell 的 OSZ_CROSS_ROOT / QEMU_PATH / PATH
  2) /workspaces/toolchain/{osz,zos}/env.sh
  3) 仓库内 tools/toolchain 软链
请任选其一后重试：
  . /workspaces/toolchain/osz/env.sh            # 推荐
  /workspaces/toolchain/osz/link-repo.sh <仓库根>   # 只建软链
EOF
    return 1
}

resolve_env || exit 2

QEMU_BIN="${QEMU_PATH:-}/bin/qemu-system-riscv32"
if [ ! -x "${QEMU_BIN}" ] && command -v qemu-system-riscv32 >/dev/null 2>&1; then
    QEMU_BIN="$(command -v qemu-system-riscv32)"
fi

# ---- 计时与汇总 ------------------------------------------------------------
START_TS=$(date +%s)
FAILED=()
STEPS=()

elapsed() { echo $(( $(date +%s) - START_TS ))s; }

banner() {
    printf '\n\033[1m== %s ==\033[0m\n' "$1"
}

# ---- ⓪ 分层红线静态检查 ---------------------------------------------------
#
# 排在最前面：它只读源码、毫秒级，而且是「结构性」错误 —— 一旦 schedule/
# 又 include 回 task.h，后面两个阶段的绿就是"在一个已经破了的约束上绿"，
# 信噪比极差。放在构建之前既省时间，也让失败原因一眼可见。
#
# 检查内容见 construct/script/check_layer_rules.py 顶部注释（S3.2）。
if [ "${RUN_LAYER}" -eq 1 ]; then
    banner "分层红线（schedule/ 去 task.h）"
    if python3 construct/script/check_layer_rules.py 2>&1 | tee /tmp/osz_layer_rules.log | tail -20; then
        STEPS+=("layer-rules: PASS")
    else
        STEPS+=("layer-rules: FAIL")
        FAILED+=("layer-rules")
    fi
fi

# ---- ① 宿主单测 ------------------------------------------------------------
if [ "${RUN_GTEST}" -eq 1 ]; then
    banner "宿主单测（gtest）"
    args=(--rebuild)
    [ "${DO_BUILD}" -eq 1 ] || args=(--run)
    args+=("${GTEST_ARGS[@]+"${GTEST_ARGS[@]}"}")
    if ./test/runtest.sh "${args[@]}" 2>&1 | tee /tmp/osz_gtest.log | tail -20; then
        if grep -q "100% tests passed" /tmp/osz_gtest.log; then
            STEPS+=("gtest: PASS")
        else
            STEPS+=("gtest: FAIL")
            FAILED+=("gtest")
        fi
    else
        STEPS+=("gtest: FAIL")
        FAILED+=("gtest")
    fi
fi

# ---- ② 板上系统级测试 ------------------------------------------------------
if [ "${RUN_SYSTEST}" -eq 1 ]; then
    banner "板上系统级测试（--backend ${BACKEND}）"
    ELF="build-test/targets/qemu_virt/test/target_qemu_test"

    build_ok=1
    if [ "${DO_BUILD}" -eq 1 ]; then
        # build_cmake.sh 会回显真实产物路径，这里以它的回显为准
        if ! ./construct/build_cmake.sh systest 2>&1 | tee /tmp/osz_systest_build.log | tail -3; then
            STEPS+=("systest 构建: FAIL")
            FAILED+=("systest-build")
            build_ok=0
        fi
        built="$(sed -n 's/^Built: //p' /tmp/osz_systest_build.log | tail -1)"
        if [ -n "${built}" ] && [ -f "${built}" ]; then
            ELF="${built}"
        fi
    fi

    # 构建失败就直接短路：镜像还是上一次的，跑出来的 PASS 是假绿。
    # （这坑真的踩过：新用例编译不过，runner 拿旧 ELF 跑出 10/10 PASS。）
    if [ "${build_ok}" -eq 0 ]; then
        STEPS+=("systest(${BACKEND}): SKIP（构建失败，不跑旧镜像）")
    elif [ ! -f "${ELF}" ]; then
        echo "Error: 找不到测试镜像 ${ELF}（先去掉 --no-build 让它构建）" >&2
        STEPS+=("systest: FAIL（无镜像）")
        FAILED+=("systest-elf")
    else
        run_args=(--backend "${BACKEND}" --elf "${ELF}")
        if [ "${BACKEND}" = "qemu" ]; then
            [ -x "${QEMU_BIN}" ] && run_args+=(--qemu "${QEMU_BIN}")
        fi
        if python3 test/sys/runner/run_systest.py "${run_args[@]}" 2>&1 \
                | tee /tmp/osz_systest.log | tail -16; then
            if grep -q "fail=0" /tmp/osz_systest.log; then
                STEPS+=("systest(${BACKEND}): PASS")
            else
                STEPS+=("systest(${BACKEND}): FAIL")
                FAILED+=("systest")
            fi
        else
            STEPS+=("systest(${BACKEND}): FAIL")
            FAILED+=("systest")
        fi
    fi
fi

# ---- 汇总 ------------------------------------------------------------------
banner "汇总（耗时 $(elapsed)）"
for s in "${STEPS[@]+"${STEPS[@]}"}"; do
    echo "  ${s}"
done

if [ ${#FAILED[@]} -gt 0 ]; then
    printf '\n\033[31m门禁未通过\033[0m：%s\n' "${FAILED[*]}"
    exit 1
fi

printf '\n\033[32m门禁通过\033[0m\n'
exit 0
