// Reads a child's stdout as lines split on "\n" alone.
//
// node:readline also ends a line at a lone "\r", and newer Node versions at U+2028
// and U+2029 too. Those characters may stand raw inside a JSON string (as
// JSON.stringify writes them), so a reply line would be cut in two there.
// This keeps the small part of readline's interface the parity scripts use:
// on/once("line"), on("close") and async iteration.
import { EventEmitter } from "node:events";
import { StringDecoder } from "node:string_decoder";

export function createInterface({ input }) {
  const lines = new EventEmitter();
  const decoder = new StringDecoder("utf8");
  let pending = "";
  const ready = [];
  const takers = [];
  let ended = false;
  const deliver = (line) => {
    lines.emit("line", line);
    const taker = takers.shift();
    if (taker) taker({ value: line, done: false });
    else if (iterating) ready.push(line);
  };
  let iterating = false;
  input.on("data", (chunk) => {
    pending += decoder.write(chunk);
    let at;
    while ((at = pending.indexOf("\n")) !== -1) {
      // A "\r" right before the "\n" goes too, as readline drops it from "\r\n".
      const line = pending.slice(0, pending[at - 1] === "\r" ? at - 1 : at);
      pending = pending.slice(at + 1);
      deliver(line);
    }
  });
  input.on("end", () => {
    pending += decoder.end();
    if (pending !== "") deliver(pending);
    pending = "";
    ended = true;
    for (const taker of takers.splice(0)) taker({ value: undefined, done: true });
    lines.emit("close");
  });
  lines[Symbol.asyncIterator] = () => {
    iterating = true;
    return {
      next: () => {
        if (ready.length > 0) return Promise.resolve({ value: ready.shift(), done: false });
        if (ended) return Promise.resolve({ value: undefined, done: true });
        return new Promise((resolve) => takers.push(resolve));
      },
      return: () => Promise.resolve({ value: undefined, done: true }),
      [Symbol.asyncIterator]() { return this; },
    };
  };
  return lines;
}
