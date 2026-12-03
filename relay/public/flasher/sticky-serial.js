// Copyright (c) Meta Platforms, Inc. and affiliates.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Sends settings to an MCP gadget over Web Serial (firmware/main/console.c).
//
// Based on Seeed-Projects/seeedstudio-muse-gadget-sdk web-flasher/sdk-token.js.
// Changed: sends several commands (>relay=, >gadget_token=, >wifi=) instead of one >sdk_token=. The gadget
// answers each with "@<name> ok" and then restarts, so each command waits for its answer and for the restart
// before the next one is sent. Opening the port can restart the gadget too, so a command is sent again until
// it is answered.

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

/** Wi-Fi command: SSID, then a tab and the password (none for an open network). */
export function wifiCommand(ssid, password) {
  if (!ssid || new TextEncoder().encode(ssid).length > 32) throw new Error("The Wi-Fi name must be 1 to 32 bytes.");
  if (new TextEncoder().encode(password).length > 64) throw new Error("The Wi-Fi password must be up to 64 bytes.");
  if (/[\t\r\n]/.test(ssid + password)) throw new Error("The Wi-Fi name and password can't contain tabs or line breaks.");
  return { name: "wifi", line: password ? `>wifi=${ssid}\t${password}` : `>wifi=${ssid}` };
}

/**
 * Sends the commands in order. Each is { name, line }. onStep(name) is called before each one.
 * Resolves when the gadget has stored them all; rejects with the reason otherwise.
 */
export async function sendSettings(port, commands, { onStep, timeoutMs = 30000, retryMs = 3000, restartMs = 2500 } = {}) {
  try {
    await port.open({ baudRate: 115200 });
  } catch (e) {
    throw new Error(`Couldn't open the port (${e.message}). Close the installer's dialog first.`);
  }
  // Leave EN and BOOT alone on boards whose bridge drives them.
  await port.setSignals({ dataTerminalReady: false, requestToSend: false }).catch(() => {});

  const answers = new Map(); // name -> "ok" | "error …"
  const reader = port.readable.getReader();
  const reading = (async () => {
    const decoder = new TextDecoder();
    let text = "";
    for (;;) {
      const { value, done } = await reader.read();
      if (done) return;
      text += decoder.decode(value, { stream: true });
      let nl;
      while ((nl = text.indexOf("\n")) >= 0) {
        const line = text.slice(0, nl).replace(/\r$/, "");
        text = text.slice(nl + 1);
        const m = line.match(/^@(\w+) (ok|error .+)$/);
        if (m) answers.set(m[1], m[2]);
      }
    }
  })().catch(() => {});

  const write = async (s) => {
    const writer = port.writable.getWriter();
    try {
      await writer.write(new TextEncoder().encode(s));
    } finally {
      writer.releaseLock();
    }
  };

  try {
    await sleep(1000); // a gadget restarted by the port opening boots first
    for (const { name, line } of commands) {
      onStep?.(name);
      answers.delete(name);
      const deadline = Date.now() + timeoutMs;
      while (!answers.has(name) && Date.now() < deadline) {
        await write(`\n${line}\n`);
        const wait = Date.now() + retryMs;
        while (!answers.has(name) && Date.now() < wait) await sleep(100);
      }
      const answer = answers.get(name);
      if (answer === "error malformed") throw new Error(`The gadget says the ${name} setting isn't valid.`);
      if (answer && answer !== "ok") throw new Error(`The gadget couldn't store the ${name} setting (${answer}).`);
      if (!answer) {
        throw new Error(
          "The gadget didn't answer. Check it runs MCP gadget firmware and you picked its port. " +
            "If it still doesn't answer, unplug it, plug it back in and try again.",
        );
      }
      await sleep(restartMs); // it restarts after each setting
    }
  } finally {
    await reader.cancel().catch(() => {});
    await reading;
    reader.releaseLock();
    await port.close().catch(() => {});
  }
}
