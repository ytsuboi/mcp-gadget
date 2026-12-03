// 伝言（デバイスの AI ボタンを押している間の録音）の形と書き起こし
//
// デバイスは 16kHz・16bit・モノラルの PCM（リトルエンディアン）をそのまま POST する。relay は WAV にして預かり、
// Workers AI の Whisper で書き起こす。書き起こしを文字で渡すのは、AI のアプリの多くがツールの結果の音声をモデルに渡さず、
// 聞けないまま作り話をすることがあるため（2026-12-01 の試作で確かめた）。

export const VOICE_SAMPLE_RATE = 16_000;
export const MAX_VOICE_SECONDS = 30;
export const MAX_VOICE_PCM_BYTES = MAX_VOICE_SECONDS * VOICE_SAMPLE_RATE * 2;
export const MIN_VOICE_PCM_BYTES = Math.round(0.3 * VOICE_SAMPLE_RATE) * 2;
/** デバイスごとに残す伝言の数。古いものから消える */
export const KEEP_VOICES = 5;
export const STT_MODEL = "@cf/openai/whisper-large-v3-turbo";

/** 16bit モノラルの PCM に WAV の見出しを付ける */
export function pcmToWav(pcm: Uint8Array, sampleRate: number): Uint8Array {
  const out = new Uint8Array(44 + pcm.length);
  const v = new DataView(out.buffer);
  const str = (at: number, s: string) => [...s].forEach((c, i) => v.setUint8(at + i, c.charCodeAt(0)));
  str(0, "RIFF");
  v.setUint32(4, 36 + pcm.length, true);
  str(8, "WAVE");
  str(12, "fmt ");
  v.setUint32(16, 16, true); // fmt の大きさ
  v.setUint16(20, 1, true); // PCM
  v.setUint16(22, 1, true); // モノラル
  v.setUint32(24, sampleRate, true);
  v.setUint32(28, sampleRate * 2, true); // 1秒のバイト数
  v.setUint16(32, 2, true); // 1サンプルのバイト数
  v.setUint16(34, 16, true); // ビット数
  str(36, "data");
  v.setUint32(40, pcm.length, true);
  out.set(pcm, 44);
  return out;
}

function base64(bytes: Uint8Array): string {
  let s = "";
  for (let i = 0; i < bytes.length; i += 0x8000) s += String.fromCharCode(...bytes.subarray(i, i + 0x8000));
  return btoa(s);
}

/**
 * 書き起こす。言語は Whisper に判断させる。
 * 試験では STT_FAKE_TEXT の文を返す（vitest.config.ts。Workers AI は手元で動かず、呼ぶと料金がかかるため）
 */
export async function transcribe(env: Env, wav: Uint8Array): Promise<string> {
  if (env.STT_FAKE_TEXT) return env.STT_FAKE_TEXT;
  const r = (await env.AI.run(STT_MODEL, { audio: base64(wav) })) as { text?: unknown };
  if (typeof r?.text !== "string") throw new Error("no text in the speech-to-text result");
  return r.text.trim();
}
