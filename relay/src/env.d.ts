// wrangler types が作らない値（試験だけで使う）
interface Env {
  /** 設定されていれば、伝言の書き起こしに Workers AI を呼ばずにこの文を返す（vitest.config.ts） */
  STT_FAKE_TEXT?: string;
}
