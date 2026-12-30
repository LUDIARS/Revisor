import * as real from "../../../../src/ui-server.mjs?parity-real";
import { recordingHandler } from "./recorder.mjs";

export * from "../../../../src/ui-server.mjs?parity-real";

export function createUiRequestHandler(options = {}) {
  return recordingHandler(real.createUiRequestHandler, options, "ui");
}
