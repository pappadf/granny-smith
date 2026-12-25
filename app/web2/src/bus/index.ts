export { initEmulator, powerOnEmulator, shutdownEmulator } from './boot';
export {
  pauseEmulator,
  resumeEmulator,
  applySchedulerMode,
  bootstrap,
  isModuleReady,
  whenModuleReady,
  gsEval,
  gsOk,
  isGsError,
  gsErrorText,
  type GsError,
  gsEvalLine,
  getRuntimePrompt,
  seedPrompt,
  shellInterrupt,
  tabComplete,
  needsContinuation,
  getModule,
  type CompletionResult,
  type CompletionCandidate,
} from './emulator';
export { routeConsole, routePrintLine } from './logSink';
export { loadMembers, type MemberInfo, type TypeDescriptor, type ArgInfo } from './systemTree';
export {
  writeRegister,
  peekL,
  peekBytes,
  listBreakpoints,
  addBreakpoint,
  removeBreakpoint,
  removeBreakpointAt,
  continueExec,
  pauseExec,
  stepInto,
  stepOver,
  stopMachine,
  restart,
  type Registers,
  type Breakpoint,
} from './debug';
export {
  opfs,
  setOpfsBackend,
  BrowserOpfs,
  writeToOPFS,
  removeFromOPFS,
  type OpfsBackend,
} from './opfs';
export { acceptFiles, processDataTransfer } from './upload';
export { processUrlMedia, parseUrlMediaParams } from './urlMedia';
export {
  maybeOfferBackgroundCheckpoint,
  isResumePending,
  resolveResume,
  saveCheckpoint,
  type SaveCheckpointResult,
} from './checkpoint';
export {
  startRecording,
  stopRecording,
  setRecorderRate,
  setRecorderAudio,
  downloadRecording,
  recordingActions,
} from './recorder';
export type { MachineConfig, RomInfo, OpfsEntry, ImageCategory, CheckpointEntry } from './types';
