#!/usr/bin/env bash
# 把 latest 这个 tag 强制指向指定 commit（tag 不存在则创建）。
#
# 为什么需要它：
#   GitHub Release 是挂在 tag 上的，而 **tag 一旦创建就不会自己前移**。
#   如果只是每次发布时更新 latest Release 的资产，tag 指针会永远停在它
#   第一次被创建的那个 commit 上 —— Release 页面显示的 commit 与实际
#   下载到的固件对不上，等于又回到"以为烧的是新版其实是旧版"的老问题。
#   API 允许 PATCH ref 时带 force:true 强推 tag，这里就靠它。
#
# 用法：pin_latest_tag.sh <40位或7位commit sha> [tag名，默认 latest]
# 需要环境变量：GITHUB_REPOSITORY、GH_TOKEN 或 GITHUB_TOKEN。
# 失败不中断构建（Release 仍会照发），但一定打印 ::warning:: 让它在
# Actions 页面上可见 —— 静默失败是这个仓库已经踩过两次的坑。
set -uo pipefail

sha="${1:-}"
tag="${2:-latest}"
repo="${GITHUB_REPOSITORY:-}"
token="${GH_TOKEN:-${GITHUB_TOKEN:-}}"

if [ -z "$sha" ] || [ -z "$repo" ] || [ -z "$token" ]; then
    echo "::warning::参数不全（sha/repo/token），跳过指向 ${tag}"
    exit 0
fi

api="https://api.github.com/repos/${repo}/git/refs/tags/${tag}"
auth=(-H "Authorization: Bearer ${token}" -H "Accept: application/vnd.github+json")
json=(-H "Content-Type: application/json")

# 1) 先尝试强推已有 tag
resp=$(curl ${CURL_EXTRA:-} -sS -w '\n%{http_code}' -X PATCH "${auth[@]}" "${json[@]}" \
    -d "{\"sha\":\"${sha}\",\"force\":true}" "$api" 2>&1) || {
    echo "::warning::PATCH ${tag} 请求异常：${resp}"
    exit 0
}
code=$(printf '%s' "$resp" | tail -n1)
body=$(printf '%s' "$resp" | sed '$d')
echo "PATCH ${tag} -> HTTP ${code}"

if [ "$code" = "200" ]; then
    echo "已把 ${tag} 指向 ${sha}"
    exit 0
fi

# 2) tag 还不存在（首次发布）：404 或 422 "Reference does not exist"
if [ "$code" = "404" ] || [ "$code" = "422" ]; then
    echo "${tag} 尚不存在，改为创建"
    resp=$(curl ${CURL_EXTRA:-} -sS -w '\n%{http_code}' -X POST "${auth[@]}" "${json[@]}" \
        -d "{\"ref\":\"refs/tags/${tag}\",\"sha\":\"${sha}\"}" \
        "https://api.github.com/repos/${repo}/git/refs" 2>&1) || {
        echo "::warning::创建 ${tag} 请求异常：${resp}"
        exit 0
    }
    code=$(printf '%s' "$resp" | tail -n1)
    body=$(printf '%s' "$resp" | sed '$d')
    echo "POST refs -> HTTP ${code}"
    if [ "$code" = "201" ]; then
        echo "已创建 ${tag} 指向 ${sha}"
        exit 0
    fi
fi

echo "::warning::移动 ${tag} 失败（HTTP ${code}），Release 资产仍会更新，但 tag 指向可能落后。响应：${body:0:300}"
exit 0
