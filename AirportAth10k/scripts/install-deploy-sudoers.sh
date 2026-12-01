#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 安装 AirportAth10k 的窄范围免密部署入口。
# 必须用管理员权限运行一次：
#   sudo sh scripts/install-deploy-sudoers.sh
#
# 安装内容：
#   /Library/PrivilegedHelperTools/airportath10k-deploy-impl.sh
#   /Library/PrivilegedHelperTools/airportath10k-deploy
#   /etc/sudoers.d/airportath10k-deploy
#
# 不写入、不保存 sudo 密码。
set -eu

[ "$(id -u)" -eq 0 ] || {
    echo "ERROR: 需要 root，请运行：sudo sh scripts/install-deploy-sudoers.sh" >&2
    exit 1
}

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJ_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
HELPER_DIR=/Library/PrivilegedHelperTools
WRAPPER="$HELPER_DIR/airportath10k-deploy"
IMPL="$HELPER_DIR/airportath10k-deploy-impl.sh"
SUDOERS=/etc/sudoers.d/airportath10k-deploy

case "${SUDO_USER:-$(id -un)}" in
    zhangjr|root) ;;
    *) echo "ERROR: sudoers 模板当前只授权 zhangjr" >&2; exit 1 ;;
esac

command -v visudo >/dev/null 2>&1 || {
    echo "ERROR: 缺少 visudo" >&2
    exit 1
}

visudo -cf "$PROJ_ROOT/scripts/airportath10k-deploy.sudoers" >/dev/null || {
    echo "ERROR: sudoers 模板校验失败" >&2
    exit 1
}

install -o root -g wheel -m 755 "$PROJ_ROOT/scripts/deploy-efi.sh" "$IMPL"
install -o root -g wheel -m 755 \
    "$PROJ_ROOT/scripts/airportath10k-deploy-wrapper.sh" "$WRAPPER"
install -o root -g wheel -m 440 \
    "$PROJ_ROOT/scripts/airportath10k-deploy.sudoers" "$SUDOERS"

visudo -c >/dev/null || {
    echo "ERROR: 系统 sudoers 校验失败，请检查 $SUDOERS" >&2
    exit 1
}

echo "OK: 已安装 $WRAPPER"
echo "OK: 已安装 $SUDOERS"
echo "后续部署：scripts/deploy-latest.sh"