#!/usr/bin/env python
"""删除 latest Release 上已有的资产，让每次发布只留本次产物（避免散文件越积越多）。

只用标准库，CI 里无需额外依赖。
需要环境变量：GITHUB_REPOSITORY（Actions 自动注入）、GITHUB_TOKEN 或 GH_TOKEN。
首次发布（release 不存在）时直接跳过，不报错。
"""
import json
import os
import urllib.error
import urllib.request

repo = os.environ.get("GITHUB_REPOSITORY", "")
token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN") or ""

if not repo or not token:
    print("缺少 GITHUB_REPOSITORY 或 token，跳过清理")
    raise SystemExit(0)

BASE = "https://api.github.com/repos/%s/releases" % repo
TAG = "latest"


def api(url, method="GET"):
    req = urllib.request.Request(url, method=method, headers={
        "Authorization": "Bearer " + token,
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": "2022-11-28",
    })
    try:
        with urllib.request.urlopen(req, timeout=25) as r:
            body = r.read()
            return r.status, (json.loads(body) if body else {})
    except urllib.error.HTTPError as e:
        return e.code, {}
    except Exception as e:                       # 网络抖动不阻断发布
        print("请求失败：%s" % e)
        return 0, {}


code, rel = api("%s/tags/%s" % (BASE, TAG))
if code != 200:
    print("latest release 尚不存在（HTTP %s），首次发布无需清理" % code)
    raise SystemExit(0)

assets = rel.get("assets", [])
if not assets:
    print("无历史资产")
    raise SystemExit(0)

for a in assets:
    c, _ = api("%s/%s/assets/%s" % (BASE, rel["id"], a["id"]), "DELETE")
    print("删除资产 %-28s HTTP %s" % (a["name"], c))

print("共清理 %d 个历史资产" % len(assets))
