#!/usr/bin/env bash
# 删除指定 Release 上已有的全部资产，让每次发布只留本次产物。
# 用法：clear_release_assets.sh [tag]
#   tag 省略时默认 latest；CI 里传当前 tag 名（如 v1.0.0）。
#   同一 tag 重复发布时，旧资产先清掉，否则会和新产物并存或在同名上传时冲突。
# 与 tools/clear_release_assets.py 相比，这里用 curl + 显式 HTTP 码：
#   - 每一步都打印结果，失败时打 ::warning:: 注解，不再静默 success
#   - 不依赖 python 的 TLS 实现（容器里 urllib 可能因 CA 缺失而失败）
# 需要环境变量：GITHUB_REPOSITORY（Actions 自动注入）、GH_TOKEN 或 GITHUB_TOKEN。
# release 尚不存在（首次发布）时正常跳过。
set -uo pipefail

tag="${1:-latest}"
repo="${GITHUB_REPOSITORY:-}"
token="${GH_TOKEN:-${GITHUB_TOKEN:-}}"

if [ -z "$repo" ] || [ -z "$token" ]; then
    echo "缺少 GITHUB_REPOSITORY 或 token，跳过清理"
    exit 0
fi

api="https://api.github.com/repos/${repo}/releases/tags/${tag}"

resp=$(curl ${CURL_EXTRA:-} -sS -w '\n%{http_code}' \
    -H "Authorization: Bearer ${token}" \
    -H "Accept: application/vnd.github+json" \
    "$api" 2>&1) || {
    echo "GET ${api} 失败：${resp}"
    exit 0
}

code=$(printf '%s' "$resp" | tail -n1)
json=$(printf '%s' "$resp" | sed '$d')

echo "GET release ${tag} -> HTTP ${code}"
if [ "${code}" = "404" ]; then
    echo "release ${tag} 尚不存在，跳过清理（首次发布正常现象）"
    exit 0
fi
if [ "${code}" != "200" ]; then
    # 401/403 是 token 或权限问题，不能当"release 不存在"混过去 ——
    # 之前那版就是这么静默成功、旧资产一直留在 Release 上的。
    echo "::warning::查询 release ${tag} 失败（HTTP ${code}），跳过清理。响应：${json:0:200}"
    exit 0
fi

printf '%s' "$json" | python3 -c "
import json, sys
d = json.load(sys.stdin)
for a in d.get('assets', []):
    print('%s\t%s' % (a['id'], a['name']))
" > /tmp/release_assets.tsv

if [ ! -s /tmp/release_assets.tsv ]; then
    echo "无历史资产"
    exit 0
fi

n=0
while IFS=$'\t' read -r id name; do
    [ -z "${id:-}" ] && continue
    c=$(curl ${CURL_EXTRA:-} -sS -o /dev/null -w '%{http_code}' -X DELETE \
        -H "Authorization: Bearer ${token}" \
        -H "Accept: application/vnd.github+json" \
        "https://api.github.com/repos/${repo}/releases/assets/${id}")
    echo "删除 ${name} -> HTTP ${c}"
    if [ "${c}" != "204" ]; then
        echo "::warning::删除 ${name} 失败（HTTP ${c}），该资产会残留在 Release 上"
    fi
    n=$((n + 1))
done < /tmp/release_assets.tsv

echo "共处理 ${n} 个资产"
