# Run your own relay

The relay is the server between your AI app and your device. It is a Cloudflare Worker, and one person's use fits in
Cloudflare's free plan. This guide sets one up with the **Deploy to Cloudflare** button (everything in the browser),
moves your device to it and connects your AI app. It takes about 30 minutes.

日本語は[下](#自分の-relay-を立てる)にあります。

```
AI app ──MCP──▶ your relay (Cloudflare Workers) ◀──WebSocket── reTerminal
```

Your relay keeps everything in your own Cloudflare account: the devices you register, the images waiting to be drawn,
sensor readings, voice messages and the AI apps' sign-ins.

## What you need

- A **Cloudflare account** (free plan is enough): https://dash.cloudflare.com/sign-up
- A **GitHub account** (or GitLab). The button copies this repository to it, and people sign in to the relay with GitHub.
- A computer with **Chrome or Edge** and a USB cable, to set up the device

## 1. Find your relay's URL

Your relay will be at

```
https://relay.<your subdomain>.workers.dev
```

To find `<your subdomain>`: Cloudflare dashboard → **Workers & Pages**. The account's workers.dev subdomain is shown
there (if you have never used Workers, the page asks you to choose one first). The rest of this guide calls the URL `<relay>`.

`relay` is the Worker's name. If you give the Worker another name in step 3, use that name here instead.

## 2. Create a GitHub OAuth app

GitHub → your picture → **Settings** → **Developer settings** → **OAuth Apps** (not *GitHub Apps*) → **New OAuth App**
(https://github.com/settings/applications/new):

| Field | Value |
|---|---|
| Application name | anything, e.g. `My MCP gadget relay` (people see it when they sign in) |
| Homepage URL | `<relay>` |
| Application description | optional; leave it empty |
| Redirect URI | `<relay>/callback` (exactly this; the relay uses this one URL for every sign-in). One is enough. |
| Allow wildcard matching | leave off |
| Enable Device Flow | leave off |
| Expire user access tokens | either; leave it as it is (the relay uses GitHub's token only once, to read your user name) |

Press **Register application**. The app's page shows the **Client ID** (it starts with `Ov23li`; you can see it again any time).
Then press **Generate a new client secret**; GitHub may ask you to confirm with your passkey, authenticator app or password. Keep the page open: you need the **Client ID** and the
secret in the next step, and GitHub shows the secret only once.

If you lose the secret, generate a new one, put it in the relay (see *Changing settings*) and delete the old one.

The relay asks GitHub only for the public profile (no scopes), and does not keep GitHub's token.

## 3. Deploy

Press the button:

[![Deploy to Cloudflare](https://deploy.workers.cloudflare.com/button)](https://deploy.workers.cloudflare.com/?url=https://github.com/ytsuboi/mcp-gadget/tree/main/relay)

You don't need to fork this repository; the button makes its own copy. Sign in to Cloudflare, and you get the
**Set up your application** page:

- **Git account**: press **New GitHub connection** (or GitLab). GitHub asks you to authorize and install
  **Cloudflare Workers and Pages**, Cloudflare's GitHub App. It needs this to create the copy of this repository in your
  account and to redeploy when the copy changes. This is separate from the OAuth app of step 2.
  - Install it on your personal account.
  - **All repositories** (the default) gives Cloudflare read and write access to all your repositories, private ones
    included. **Only select repositories** limits it to the ones you pick. Only select is enough: in our test, with one
    repository picked, the button still created the new copy and deployed it.
  - The first time, after installing the app you may land on a different Cloudflare page ("Select a repository").
    Don't continue there; go back and press the Deploy button again. Your entries are gone, so fill them in again.
  - You can remove the app later: GitHub → Settings → Applications → Installed GitHub Apps.
  - If you'd rather not connect GitHub to Cloudflare, deploy from your computer instead (see *Option* below).
- **Create private Git repository**: your choice. The copy works either way. The secrets below are kept by Cloudflare
  (in the Worker's settings), not written to the repository, so a public copy does not reveal them.
- **Project name**: the Worker's name. Keep `relay` (or the name you used in step 1).
- **KV namespace**: keep **Create new**; any name is fine.
- **Secrets** (shown as dots while you type):

  | Name | Value |
  |---|---|
  | `GITHUB_CLIENT_ID` | the OAuth app's Client ID |
  | `GITHUB_CLIENT_SECRET` | the client secret |
  | `ALLOWED_USERS` | your GitHub user name. Separate several with commas. `*` lets **anyone with a GitHub account** use your relay (and your free-plan quota). |

Press **Deploy**. Cloudflare builds the relay and creates its storage (KV and Durable Objects); there is nothing
else to create. When it finishes, the dashboard shows the Worker's URL. If it differs from step 1, change the OAuth app's
Homepage URL and redirect URI to match.

## 4. Check the relay

Open `<relay>/` in your browser. You should see the guide page. Then open `<relay>/flasher/` and press
**Sign in with GitHub**. After GitHub, you come back to the Web Flasher signed in.

## 5. Move your device to your relay

On `<relay>/flasher/` (Chrome or Edge), connect the device by USB:

1. **Device**: pick your board.
2. **Install firmware**: only for a new device or to update the firmware. A device already running this firmware
   (for example, one set up on the trial relay) can skip this.
3. **Send settings**: tick **Connect to this relay**, choose **Register a new device**, give it a name, enter the Wi-Fi
   (2.4 GHz) and press **Send settings**.

The device restarts and connects to your relay. It now has a token from your relay; the old relay is no longer used.

## 6. Connect your AI app

Add `<relay>/mcp` as an MCP server (Claude: "custom connector", ChatGPT: "app"). The steps for each app are on your
relay's guide page (`<relay>/`). On first use, the relay shows a consent page, then GitHub sign-in.

Try it: ask the AI to "list my gadgets", then to draw something.

## Changing settings

Cloudflare dashboard → **Workers & Pages** → your Worker → **Settings** → **Variables and Secrets**. Edit `ALLOWED_USERS`
or the GitHub secrets there; the change takes effect at once and is kept across deploys.

## Updating

Your copy of the repository does not follow this one by itself, and a plain `git pull` from here does not fit it
(the copy holds only the `relay/` folder). Run the update script that comes with the copy; it needs git, curl and tar
(macOS, Linux, or Git Bash / WSL on Windows):

```sh
git clone https://github.com/<you>/<your copy>.git
cd <your copy>
sh scripts/update-from-upstream.sh
git commit -m "Update from mcp-gadget" && git push
```

The script replaces the files with the latest `relay/` of this repository and keeps your Worker's name and KV namespace id.
When you push, Cloudflare redeploys your relay. Your data and secrets are kept. A new firmware comes with the update;
flash it from `<relay>/flasher/` (Install firmware), and the settings on the device are kept.

## Option: deploy from your computer

If you prefer the command line to the button, you need **Node.js 22.12 or later** and **git**.
Do steps 1 and 2 above, then:

```sh
git clone https://github.com/ytsuboi/mcp-gadget.git
cd mcp-gadget/relay
npm install
npx wrangler login                              # opens the browser to sign in to Cloudflare
npx wrangler deploy                             # prints the relay's URL
npx wrangler secret put GITHUB_CLIENT_ID        # each asks for the value
npx wrangler secret put GITHUB_CLIENT_SECRET
npx wrangler secret put ALLOWED_USERS
```

Then continue from step 4. To update: `git pull`, `npm install`, `npx wrangler deploy`. To see the relay's logs while
you try something: `npx wrangler tail`.

## Limits of the free plan

For one person and a few devices the free plan is enough. What runs out first:

- **Workers AI** (voice message transcription) has a daily free allowance (10,000 Neurons a day when written).
  Whisper uses roughly 47 Neurons per minute of audio. When it runs out, voice messages are kept but not transcribed until the next day.
- **Requests**: devices wake every 15 minutes on battery, which is far below the daily request limit.

Check Cloudflare's current pricing pages if you plan to share the relay with many people.

## Using your own domain

A custom domain is optional. If you add one (your Worker → **Settings** → **Domains & Routes**):

- Change the OAuth app's Homepage URL and redirect URI to the new domain.
- Send settings to each device again from the new `<relay>/flasher/` (Connect to this relay, pick the registered device).
- Add the new `<relay>/mcp` in your AI apps and remove the old one.

The relay takes its URL from the request, so nothing needs changing in the code. Set `PUBLIC_URL` only if the relay is
behind something that changes the host name.

## Troubleshooting

| You see | Cause and fix |
|---|---|
| GitHub: "The redirect_uri is not associated with this application" | The OAuth app's redirect URI is not exactly `<relay>/callback`. Fix it in the OAuth app (same scheme and host; no trailing path). |
| "GitHub login is not configured." | A GitHub secret is missing. Add it under Settings → Variables and Secrets. |
| "This relay only accepts certain GitHub accounts" | Your GitHub user name is not in `ALLOWED_USERS`. Fix it under Settings → Variables and Secrets. |
| The device stays offline | Check the Wi-Fi is 2.4 GHz and the password, then send settings again. On battery the device sleeps and wakes every 15 minutes; press a button to wake it. |
| The AI app says it can't connect | The URL must end with `/mcp`. Remove the server in the AI app and add it again to redo the sign-in. |

The Worker's **Logs** tab in the dashboard shows what the relay did.

## Removing the relay

Delete the Worker in the Cloudflare dashboard (your Worker → Settings → Delete), and the KV namespace under
**Storage & Databases** → **KV**. Also delete the GitHub OAuth app and, if you like, your copy of the repository.
Devices set up for the relay stop connecting; send them settings for another relay.

---

## 自分の relay を立てる

relay は、AI のアプリとデバイスの間に立つサーバーです。Cloudflare の Worker で動き、1人で使う分なら Cloudflare の無料プランに収まります。
この手順では、**Deploy to Cloudflare** ボタンで relay を立て（ブラウザだけで済みます）、デバイスをそちらにつなぎ替え、AI のアプリをつなぎます。
30分ほどかかります。

登録したデバイス、描く前の画像、センサーの値、伝言、AI のアプリのログインは、すべて自分の Cloudflare のアカウントに置かれます。

### 用意するもの

- **Cloudflare のアカウント**（無料プランで足ります）: https://dash.cloudflare.com/sign-up
- **GitHub のアカウント**。ボタンがこのリポジトリをここに写します。relay へのログインにも使います。
- デバイスの設定に使う、**Chrome か Edge** の入ったパソコンと USB ケーブル

### 1. relay の URL を調べる

relay の URL は次のようになります。

```
https://relay.<サブドメイン>.workers.dev
```

`<サブドメイン>` は、Cloudflare のダッシュボード → **Workers & Pages** に出ています（Workers を使ったことがなければ、先に決めるよう聞かれます）。
以下では、この URL を `<relay>` と書きます。

`relay` は Worker の名前です。手順3で別の名前にするなら、ここもその名前にします。

### 2. GitHub の OAuth アプリを作る

GitHub → 右上のアイコン → **Settings** → **Developer settings** → **OAuth Apps**（*GitHub Apps* ではありません）→ **New OAuth App**
（https://github.com/settings/applications/new）:

| 項目 | 入れるもの |
|---|---|
| Application name | 何でもよい。例: `My MCP gadget relay`（ログインのときに表示されます） |
| Homepage URL | `<relay>` |
| Application description | 任意。空のままでよい |
| Redirect URI | `<relay>/callback`（このとおりに。relay はすべてのログインでこの1つの URL を使います）。1つで足ります |
| Allow wildcard matching | オフのまま |
| Enable Device Flow | オフのまま |
| Expire user access tokens | どちらでもよいので、そのまま（relay が GitHub のトークンを使うのは、ユーザー名を読む1回だけです） |

**Register application** を押すと、アプリのページに **Client ID** が出ます（`Ov23li` で始まる文字列。あとでいつでも見られます）。
続けて **Generate a new client secret** を押します。パスキー、認証アプリ、パスワードのどれかで本人確認を求められることがあります。次の手順で **Client ID** と secret を使うので、
このページは開いたままにしてください。secret は一度しか表示されません。

secret をなくしたら、新しく作って relay に入れ直し（「設定を変える」）、古いものを消してください。

relay が GitHub に求める権限は公開プロフィールだけです（scope なし）。GitHub のトークンは保存しません。

### 3. デプロイする

このボタンを押します。

[![Deploy to Cloudflare](https://deploy.workers.cloudflare.com/button)](https://deploy.workers.cloudflare.com/?url=https://github.com/ytsuboi/mcp-gadget/tree/main/relay)

このリポジトリをフォークする必要はありません。ボタンが自分で写しを作ります。Cloudflare にログインすると、
**Set up your application** の画面になります。

- **Git account**: **New GitHub connection**（か GitLab）を押します。GitHub で、Cloudflare の GitHub App である
  **Cloudflare Workers and Pages** の許可とインストールを求められます。これは、このリポジトリの写しを自分のアカウントに作り、
  写しが変わったときにデプロイし直すために要ります。手順2の OAuth アプリとは別物です。
  - インストール先は、自分の個人アカウントを選びます。
  - **All repositories**（最初に選ばれています）にすると、Cloudflare は非公開のものを含むすべてのリポジトリを読み書きできます。
    **Only select repositories** にすると、選んだものだけに絞れます。Only select で足ります。
    試したところ、リポジトリを1つ選んだだけでも、ボタンは新しい写しを作ってデプロイできました。
  - 初めてのときは、App を入れた後に Cloudflare の別の画面（「Select a repository」）に戻されることがあります。
    そこでは進めず、もう一度 Deploy ボタンを押してください。入力は消えているので、入れ直します。
  - あとで外せます: GitHub → Settings → Applications → Installed GitHub Apps。
  - GitHub と Cloudflare をつなぎたくなければ、手元のパソコンからデプロイしてください（下の「別の方法」）。
- **Create private Git repository**: どちらでもかまいません。写しはどちらでも動きます。下の secret は Cloudflare
  （Worker の設定）に保存され、リポジトリには書かれないので、写しが public でも漏れません。
- **Project name**: Worker の名前です。`relay` のまま（または手順1で使った名前）。
- **KV namespace**: **Create new** のまま。名前は何でもかまいません。
- **Secrets**（入力中は伏せ字で表示されます）:

  | 名前 | 入れるもの |
  |---|---|
  | `GITHUB_CLIENT_ID` | OAuth アプリの Client ID |
  | `GITHUB_CLIENT_SECRET` | client secret |
  | `ALLOWED_USERS` | 自分の GitHub のユーザー名。複数ならカンマで区切る。`*` にすると、**GitHub のアカウントがあれば誰でも**使えます（自分の無料プランの枠も使われます） |

**Deploy** を押します。Cloudflare が relay をビルドし、保存先（KV と Durable Object）も作ります。ほかに作るものはありません。
終わると、ダッシュボードに Worker の URL が出ます。手順1と違っていたら、OAuth アプリの Homepage URL と Redirect URI をそれに合わせてください。

### 4. relay を確かめる

ブラウザで `<relay>/` を開くと、案内ページが出ます。続けて `<relay>/flasher/` を開き、**GitHub でログイン**を押します。
GitHub から戻ってきて、Web Flasher にログインした状態になれば成功です。

### 5. デバイスを自分の relay につなぎ替える

Chrome か Edge で `<relay>/flasher/` を開き、デバイスを USB でつなぎます。

1. **Device**: 機種を選ぶ。
2. **ファームを書き込む**: 新しいデバイスか、ファームを新しくするときだけ。このファームがすでに入っているデバイス（お試しの relay で使っていたものなど）は飛ばせます。
3. **設定を送る**: **この relay につなぐ** にチェックを入れ、**新しいデバイスとして登録する** を選び、名前と Wi-Fi（2.4GHz）を入れて **設定を送る** を押す。

デバイスは再起動して、自分の relay につながります。トークンは自分の relay が発行したものに替わり、前の relay はもう使いません。

### 6. AI のアプリをつなぐ

`<relay>/mcp` を MCP サーバーとして足します（Claude は「カスタムコネクタ」、ChatGPT は「アプリ」）。アプリごとの手順は、
自分の relay の案内ページ（`<relay>/`）にあります。最初に relay の同意画面が出て、続けて GitHub でログインします。

AI に「ガジェットの一覧を見せて」と頼み、続けて何か描かせてみてください。

### 設定を変える

Cloudflare のダッシュボード → **Workers & Pages** → 自分の Worker → **Settings** → **Variables and Secrets** で、`ALLOWED_USERS` や
GitHub の secret を変えられます。変更はすぐに効き、デプロイし直しても残ります。

### 更新する

自分の GitHub の写しは、このリポジトリの更新を自動では取り込みません。写しには `relay/` の中身だけが入っているので、
ここから `git pull` しても形が合いません。写しに入っている更新のスクリプトを使ってください。git、curl、tar が要ります
（macOS、Linux、Windows なら Git Bash か WSL）。

```sh
git clone https://github.com/<自分>/<写しの名前>.git
cd <写しの名前>
sh scripts/update-from-upstream.sh
git commit -m "Update from mcp-gadget" && git push
```

スクリプトは、ファイルをこのリポジトリの最新の `relay/` で置き換えます。Worker の名前と KV の id はそのまま残します。
push すると、Cloudflare が relay をデプロイし直します。データと secret はそのまま残ります。新しいファームも一緒に入ってくるので、
`<relay>/flasher/` の「ファームを書き込む」で書き込みます。デバイスの設定は残ります。

### 別の方法: 手元のパソコンからデプロイする

ボタンではなくコマンドで立てたいときは、**Node.js 22.12 以上**と **git** が要ります。上の手順1と2を済ませてから:

```sh
git clone https://github.com/ytsuboi/mcp-gadget.git
cd mcp-gadget/relay
npm install
npx wrangler login                              # ブラウザが開くので、Cloudflare にログインする
npx wrangler deploy                             # 最後に relay の URL が出る
npx wrangler secret put GITHUB_CLIENT_ID        # どれも値を聞いてくる
npx wrangler secret put GITHUB_CLIENT_SECRET
npx wrangler secret put ALLOWED_USERS
```

続きは手順4からです。更新は `git pull`、`npm install`、`npx wrangler deploy`。試しながら relay のログを見るには `npx wrangler tail` を使います。

### 無料プランの上限

1人で数台なら、無料プランで足ります。先に尽きるのは次のものです。

- **Workers AI**（伝言の文字起こし）には1日の無料の枠があります（執筆時点で1日 10,000 Neuron）。Whisper は音声1分あたり約47 Neuron です。
  尽きると、伝言は残りますが、翌日まで文字に起こされません。
- **リクエスト数**: 電池で動いているデバイスは15分ごとに起きるだけなので、1日の上限よりずっと少なくて済みます。

大勢で使う予定なら、Cloudflare の最新の料金のページを確かめてください。

### 独自ドメインを使う

独自ドメインは任意です。足すなら（自分の Worker → **Settings** → **Domains & Routes**）、次も変えます。

- OAuth アプリの Homepage URL と Redirect URI を新しいドメインにする。
- 新しい `<relay>/flasher/` から、各デバイスに設定を送り直す（この relay につなぐ、登録済みのデバイスを選ぶ）。
- AI のアプリで新しい `<relay>/mcp` を足し、古いものを消す。

relay は自分の URL をリクエストから割り出すので、コードを変える必要はありません。`PUBLIC_URL` は、ホスト名を書き換える何かの後ろに relay を置くときだけ設定します。

### うまくいかないとき

| 出るもの | 原因と直し方 |
|---|---|
| GitHub に「The redirect_uri is not associated with this application」 | OAuth アプリの Redirect URI が `<relay>/callback` と一致していない。OAuth アプリで直す（https とホスト名を同じに、後ろにパスを付けない） |
| 「GitHub login is not configured.」 | GitHub の secret が入っていない。Settings → Variables and Secrets で足す |
| 「この relay は、決められた GitHub アカウントだけが使えます」 | 自分のユーザー名が `ALLOWED_USERS` にない。Settings → Variables and Secrets で直す |
| デバイスがオフラインのまま | Wi-Fi が 2.4GHz か、パスワードが合っているかを確かめ、設定を送り直す。電池のときは眠っていて15分ごとに起きるので、ボタンを押して起こす |
| AI のアプリがつなげないと言う | URL の最後が `/mcp` か確かめる。AI のアプリでサーバーを消して足し直すと、ログインからやり直せる |

ダッシュボードの Worker の **Logs** のタブで、relay が何をしたかを見られます。

### relay を消す

Cloudflare のダッシュボードで Worker を消し（自分の Worker → Settings → Delete）、**Storage & Databases** → **KV** で KV も消します。
GitHub の OAuth アプリと、必要なら自分の GitHub の写しも消してください。その relay 向けに設定したデバイスはつながらなくなるので、別の relay の設定を送ってください。
