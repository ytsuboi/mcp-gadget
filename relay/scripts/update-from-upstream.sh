#!/bin/sh
# Update a relay made with the Deploy to Cloudflare button to the latest version of
# https://github.com/ytsuboi/mcp-gadget (its relay/ folder).
#
#   sh scripts/update-from-upstream.sh      # at the top of your relay's repository (where wrangler.jsonc is)
#   git commit -m "Update from mcp-gadget" && git push
#
# The button's copy holds only the relay/ folder, at the top, so `git pull` from mcp-gadget does not fit it.
# This replaces the files with relay/ of mcp-gadget, keeping your Worker's name and KV namespace id in wrangler.jsonc
# (and the name in package.json), which Cloudflare set when it made the copy.
# Your secrets live in Cloudflare, not here, so they are kept. Cloudflare redeploys when you push.
# Needs git, curl and tar (macOS, Linux, or Git Bash / WSL on Windows).
#
# ボタンで作った写しは relay/ の中身だけなので、mcp-gadget から git pull できない。代わりにこれで relay/ の中身に置き換える。
# wrangler.jsonc の Worker の名前と KV の id、package.json の名前（Cloudflare が書き換える）は残す
set -eu
# 自分自身も置き換えるので、全体を関数にして読み終えてから動かす
main() {
UPSTREAM=${UPSTREAM:-https://github.com/ytsuboi/mcp-gadget}
BRANCH=${BRANCH:-main}

if [ ! -f wrangler.jsonc ] || [ ! -d .git ]; then
  echo "Run this at the top of your relay's repository (the folder with wrangler.jsonc)." >&2
  exit 1
fi
if ! git diff --quiet || ! git diff --cached --quiet; then
  echo "You have uncommitted changes. Commit or stash them first." >&2
  exit 1
fi

name=$(sed -n 's/^  "name": "\(.*\)",$/\1/p' wrangler.jsonc)
pkg=$(sed -n '1,5s/^  "name": "\(.*\)",$/\1/p' package.json 2>/dev/null || true)
kvid=$(sed -n 's/.*"binding": *"OAUTH_KV", *"id": *"\([0-9a-f]*\)".*/\1/p' wrangler.jsonc)

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
echo "Downloading $UPSTREAM ($BRANCH)..."
curl -fsSL "$UPSTREAM/archive/refs/heads/$BRANCH.tar.gz" | tar -xz -C "$tmp"
src=$(echo "$tmp"/*/relay)
if [ ! -f "$src/wrangler.jsonc" ]; then
  echo "relay/ not found in the download." >&2
  exit 1
fi

# 追跡しているファイルを消してから写す（向こうで消えたファイルも消える）
git ls-files -z | xargs -0 rm -f
cp -R "$src"/. .

# Worker の名前と KV の id を戻す
if [ -n "$name" ]; then
  sed -i.bak "s/^  \"name\": \".*\",\$/  \"name\": \"$name\",/" wrangler.jsonc
fi
if [ -n "$kvid" ]; then
  sed -i.bak "s/{ *\"binding\": *\"OAUTH_KV\" *}/{ \"binding\": \"OAUTH_KV\", \"id\": \"$kvid\" }/" wrangler.jsonc
fi
if [ -n "$pkg" ]; then
  sed -i.bak "1,5s/^  \"name\": \".*\",\$/  \"name\": \"$pkg\",/" package.json
fi
rm -f wrangler.jsonc.bak package.json.bak

git add -A
if git diff --cached --quiet; then
  echo "Already up to date."
  exit 0
fi
git diff --cached --stat | tail -n 20
echo
echo "Worker name: ${name:-?}  KV id: ${kvid:-?}"
echo "Now commit and push; Cloudflare redeploys your relay:"
echo "  git commit -m \"Update from mcp-gadget\" && git push"
}
main "$@"
exit
