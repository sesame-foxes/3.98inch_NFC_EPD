#!/usr/bin/env bash
# 删除已存在的 latest Release（只删 Release，保留 tag），
# 让随后的发布动作创建一条全新的 Release。
#
# 为什么必须删：
#   softprops/action-gh-release 遇到同名 tag 的已有 Release 时走 PATCH，
#   只更新正文与资产。GitHub 的 published_at（页面显示的 "released this ..."）
#   是首次发布的时间，PATCH 不会改它 —— 于是 latest 页面永远停在第一次
#   创建它的那一天，看起来"不是刚生成的版本"。只有删掉重建才会拿到新的
#   published_at。
#
#   顺带一个反直觉点，别拿 created_at 判断新旧：
#   对由 tag 触发的 Release，created_at 取的是 tag 指向 commit 的
#   committer date（实测 v0.1.0/v0.1.1/v0.1.2 三条都精确等于各自 commit
#   时间）。tag 被 force 移动后它也跟着变，所以本次 v0.1.2 与 latest
#   的 created_at 完全相同，只有 published_at 不同。
#
# 副作用（可接受）：
#   - 删除后 GitHub 会把 Latest 徽章临时给版本号最大的 v Release，
#     随后发布动作用 make_latest: true 夺回，中间只有几秒
#   - Release id 变化，下载计数与表情反应清零；下载链接基于 tag 名，不受影响
#   - tag 不动，所以 assets 的下载地址不会出现 404 窗口
#
# 用法：recreate_latest_release.sh [tag名，默认 latest]
# 需要环境变量：GITHUB_REPOSITORY、GH_TOKEN 或 GITHUB_TOKEN。
# 失败不中断构建（Release 仍会照发，只是发布时间不刷新），
# 但一定打印 ::warning:: —— 静默失败是这个仓库已经踩过两次的坑。
set -uo pipefail

tag="${1:-latest}"
repo="${GITHUB_REPOSITORY:-}"
token="${GH_TOKEN:-${GITHUB_TOKEN:-}}"

if [ -z "$repo" ] || [ -z "$token" ]; then
    echo "::warning::缺少 GITHUB_REPOSITORY 或 token，跳过删除旧 ${tag} Release"
    exit 0
fi

auth=(-H "Authorization: Bearer ${token}" -H "Accept: application/vnd.github+json")
api="https://api.github.com/repos/${repo}/releases/tags/${tag}"

# 1) 查当前 Release 的 id
resp=$(curl ${CURL_EXTRA:-} -sS -w '\n%{http_code}' "${auth[@]}" "$api" 2>&1) || {
    echo "::warning::GET ${tag} Release 请求异常：${resp}"
    exit 0
}
code=$(printf '%s' "$resp" | tail -n1)
body=$(printf '%s' "$resp" | sed '$d')
echo "GET release ${tag} -> HTTP ${code}"

if [ "$code" = "404" ]; then
    echo "${tag} Release 尚不存在，无需删除（首次发布正常现象）"
    exit 0
fi

if [ "$code" != "200" ]; then
    echo "::warning::查询 ${tag} Release 失败（HTTP ${code}），保留旧 Release 继续发布。响应：${body:0:200}"
    exit 0
fi

id=$(printf '%s' "$body" | python3 -c 'import json,sys; print(json.load(sys.stdin)["id"])' 2>/dev/null || true)
if [ -z "$id" ]; then
    echo "::warning::解析 ${tag} Release id 失败，保留旧 Release 继续发布"
    exit 0
fi

old_pub=$(printf '%s' "$body" | python3 -c 'import json,sys; print(json.load(sys.stdin).get("published_at"))' 2>/dev/null || true)
old_assets=$(printf '%s' "$body" | python3 -c 'import json,sys; print(",".join(a["name"] for a in json.load(sys.stdin).get("assets",[])))' 2>/dev/null || true)
echo "当前 ${tag}: id=${id} published_at=${old_pub} assets=[${old_assets}]"

# 2) 删除 Release。不带任何参数时 GitHub 只删 Release，tag 原样保留，
#    所以 /releases/download/latest/... 不会出现 404 窗口。
resp=$(curl ${CURL_EXTRA:-} -sS -w '\n%{http_code}' -X DELETE "${auth[@]}" \
    "https://api.github.com/repos/${repo}/releases/${id}" 2>&1) || {
    echo "::warning::DELETE ${tag} Release 请求异常：${resp}"
    exit 0
}
code=$(printf '%s' "$resp" | tail -n1)
body=$(printf '%s' "$resp" | sed '$d')
echo "DELETE release ${id} (${tag}) -> HTTP ${code}"

if [ "$code" = "204" ] || [ "$code" = "200" ]; then
    echo "${tag} Release 已删除，随后会重新创建 —— published_at 将刷新为本次构建时间"
else
    echo "::warning::删除 ${tag} Release 失败（HTTP ${code}），发布将退化为更新原条目（发布时间不刷新）。响应：${body:0:200}"
fi
exit 0
