/**
 * Which of this window's own fader moves the server has not confirmed yet.
 *
 * Every applied value is broadcast to every pane, the one it came from too.
 * On a slow network a drag's in-between values are still coming back after
 * the finger has left; following them would replay the gesture. So each move
 * carries this window's name and a rising number, the server says which it has
 * dealt with (`acks` in a remote_levels frame), and until the latest one is
 * confirmed the fader stays where the hand put it.
 *
 * Pure, so the client tests can import it (client/tests/remote-moves-tests.mjs).
 */

/** Longer than a poor WLAN takes; after it, ask the server what is true. */
export const ACK_TIMEOUT_MS = 3000;

export type RemoteAcks = Record<string, Record<string, number>>;

export class RemoteMoves {
  private seq = 0;
  private readonly waiting = new Map<string, { seq: number; until: number }>();

  readonly client: string;

  constructor(client: string) {
    this.client = client;
  }

  /** A move of `id` goes out now: the number to send with it. */
  sent(id: string, now: number): number {
    this.waiting.set(id, { seq: ++this.seq, until: now + ACK_TIMEOUT_MS });
    return this.seq;
  }

  /** Take in a frame's `acks`. */
  confirm(acks: RemoteAcks | undefined): void {
    for (const [id, by] of Object.entries(acks ?? {})) {
      const w = this.waiting.get(id);
      if (w && Number(by?.[this.client]) >= w.seq) this.waiting.delete(id);
    }
  }

  /** Whether `id` still shows this hand's value rather than the server's. */
  isWaiting(id: string): boolean {
    return this.waiting.has(id);
  }

  /** Give up on moves nobody confirmed in time; true if there were any. */
  expire(now: number): boolean {
    let any = false;
    for (const [id, w] of this.waiting) {
      if (now >= w.until) { this.waiting.delete(id); any = true; }
    }
    return any;
  }

  clear(): void {
    this.waiting.clear();
  }
}
