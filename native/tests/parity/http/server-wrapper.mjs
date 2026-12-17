import * as real from "../../../../src/server.mjs?parity-real";
import { recordingHandler } from "./recorder.mjs";

export * from "../../../../src/server.mjs?parity-real";

export function createRequestHandler(options = {}) {
  return recordingHandler(real.createRequestHandler, options, "api");
}
