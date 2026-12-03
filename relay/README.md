# MCP gadget relay

The relay of [MCP gadget](https://github.com/ytsuboi/mcp-gadget): the server between your AI apps and your e-paper
devices. It runs on Cloudflare Workers + Durable Objects and serves:

- `/mcp`: the MCP server your AI app connects to (OAuth 2.1, sign-in with GitHub)
- `/`: a guide page (how to connect each AI app)
- `/flasher/`: the Web Flasher (install the firmware and send settings to a device over USB)

日本語の詳しい説明は [README.ja.md](README.ja.md) にあります。

## If this is your copy

If the **Deploy to Cloudflare** button made this repository, it is your own relay's source:

- **Deploys**: every push to `main` makes Cloudflare build and deploy your relay again.
- **Settings**: `ALLOWED_USERS`, `GITHUB_CLIENT_ID` and `GITHUB_CLIENT_SECRET` are secrets kept by Cloudflare, not in this
  repository. Change them in the Cloudflare dashboard → Workers & Pages → your Worker → Settings → Variables and Secrets.
- **Updating**: this copy does not follow mcp-gadget by itself, and a plain `git pull` from mcp-gadget does not fit it
  (it holds only mcp-gadget's `relay/` folder). Run the update script instead:

  ```sh
  git clone https://github.com/<you>/<this repository>.git
  cd <this repository>
  sh scripts/update-from-upstream.sh
  git commit -m "Update from mcp-gadget" && git push
  ```

  It replaces the files with the latest `relay/` of mcp-gadget and keeps your Worker's name and KV namespace id.

The whole guide, including troubleshooting: [SELF-HOSTING.md](https://github.com/ytsuboi/mcp-gadget/blob/main/SELF-HOSTING.md).

## Development

```sh
npm install
cp .dev.vars.example .dev.vars   # a GitHub OAuth app for http://localhost:8787/callback
npm test                         # vitest on the Workers runtime
npm run dev                      # http://localhost:8787
```

The design notes, endpoints and device messages are described in [README.ja.md](README.ja.md) (Japanese).

## License

Apache License 2.0. See [mcp-gadget](https://github.com/ytsuboi/mcp-gadget) for the license and third-party notices.
