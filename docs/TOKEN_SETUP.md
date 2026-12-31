# Getting your Discord token (2 minutes)

The daemon needs your Discord **user session token**. It goes in
`/data/orbisRPC/config.json`, in the `"token"` slot.

## Step 1 — copy the token and browser match in one go

Discord only accepts a token when orbisRPC looks like the browser that
token came from. A token from Edge on Windows paired with a fake Mac Chrome
login gets rejected with `4004`. You do not need to understand the fields:
the helper below copies everything from your browser.

1. On your PC/Mac, open Discord in the browser you normally use (Chrome,
   Edge, Brave, Firefox, Opera, ...) and press **F12** (DevTools).
2. At the top of the Console panel, make sure the context dropdown says
   **`top`** — not a worker. (Wrong context gives
   `localStorage is not defined`.)
3. Paste this and hit Enter:
   ```js
   (() => {
     const u = navigator.userAgent;
     const brands = navigator.userAgentData?.brands || [];
     const pick = re => u.match(re)?.[1] || "";
     const br = /Edg\//.test(u) ? ["Edge", pick(/Edg\/([\d.]+)/)]
       : /OPR\//.test(u) ? ["Opera", pick(/OPR\/([\d.]+)/)]
       : /Firefox\//.test(u) ? ["Firefox", pick(/Firefox\/([\d.]+)/)]
       : /Chrome\//.test(u) ? ["Chrome", pick(/Chrome\/([\d.]+)/)]
       : ["Safari", pick(/Version\/([\d.]+)/)];
     let token = localStorage.getItem("token");
     if (token && token[0] === '"') token = JSON.parse(token);
     const out = {
       token,
       web_identity: {
         browser: br[0],
         os: /Windows/.test(u) ? "Windows"
           : /Mac OS X/.test(u) ? "Mac OS X"
           : /Linux/.test(u) ? "Linux" : "",
         browser_version: br[1],
         os_version: navigator.userAgentData?.platformVersion || "",
         user_agent: u,
         sec_ch_ua: brands.map(b => `"${b.brand}";v="${b.version}"`).join(", "),
         locale: navigator.language || "en-US",
         timezone: Intl.DateTimeFormat().resolvedOptions().timeZone || "",
         accept_language: (navigator.languages || []).join(",") || navigator.language || "en-US",
         client_build: Number(window.GLOBAL_ENV?.BUILD_NUMBER) || 700817
       }
     };
     console.log(out);
     copy(JSON.stringify(out, null, 2));
   })()
   ```
   It copies a block to your clipboard. The token looks like
   `MTM4...Gs0Z...-Tcr8...` (three parts separated by dots).
   The `web_identity` part is just the browser info and is safe to share;
   **the token is not**.

Do NOT paste the token into any Discord chat or server — Discord
auto-invalidates leaked tokens on sight, and then it stops working.

## Step 2 — paste it into config.json

1. Open `/data/orbisRPC/config.json` on the PS4 (FTP it to your PC,
   edit, send it back — or edit in place). If the daemon has not run yet and
   `/data/orbisRPC/` does not exist, create it and copy
   `config/config.json` there first.
2. Paste the copied block into the file:
   - If you have not customized any other settings, **replace the whole file**
     with the copied block. That is a complete valid config.
   - If you kept other settings, keep them and make sure both `"token"` and
     `"web_identity"` from the copied block are in the file.

   It will look like:
   ```json
   {
     "token": "paste-it-here",
     "web_identity": {
       "browser": "Chrome",
       "os": "Windows",
       "browser_version": "131.0.0.0",
       "os_version": "10.0.0",
       "user_agent": "Mozilla/5.0 ...",
       "sec_ch_ua": "\"Google Chrome\";v=\"131\", ...",
       "locale": "en-US",
       "timezone": "America/New_York",
       "accept_language": "en-US,en",
       "client_build": 700817
     }
   }
   ```
   Extra spaces/quotes/newlines or a `Bot ` / `Bearer ` prefix are cleaned up
   on load, but the token itself must be the current one. If `web_identity`
   is missing, orbisRPC falls back to its old Mac Chrome browser match, which
   can still hit 4004 on Windows/Linux tokens.
3. Save, and launch the payload. GoldHEN 14+ uses
   `/data/payloads/orbisRPC.bin`; older GoldHEN / elfldr uses
   `/data/payloads/orbisRPC.elf`. Keep only one copy and one launch method
   (not both a manual launch and an auto-run entry). The daemon re-reads
   `config.json` every few seconds, so you do not need to reboot after
   editing the token.

## Step 3 — check it worked

- Launch a game → your Discord profile shows it within ~30 seconds.
- In `log.txt`: `discord: gateway ready`, no `4004` lines.
- If you see `gateway closed during auth: 4004`, the token is dead —
  redo Step 1 (password changes and "log out everywhere" kill tokens).

One account per token. Each login mints a fresh one; old copies die. Do not
log out of the browser you copied the token from until orbisRPC has connected —
a browser logout rotates/invalidates the token and produces `close 4004`
("Discord token invalid or expired - paste a fresh token in config.json").

If you are testing a per-user Discord application id, `config.json` accepts
`"application_id"` or its alias `"clientID"`.
