// Typed view of the jusprin-agent-bridge protocol. The canonical shared
// source is resources/jusprin/agent/protocol.json; the constants here are
// derived from it at build time so the page and the native host cannot
// silently disagree about the protocol name or version.

import protocolJson from '@resources/jusprin/agent/protocol.json';
import type { SignInEmailStep, SignInPhase } from '../components/SignInDoor';

export const PROTOCOL_NAME: string = protocolJson.name;
export const PROTOCOL_VERSION: number = protocolJson.version;
export const PAGE_CAPABILITIES: string[] = protocolJson.capabilities;

export type PageMessageType =
  | 'hello'
  | 'state_request'
  | 'user_message'
  | 'stop_generation'
  | 'retry_message'
  | 'tool_cancel'
  | 'work_cancel'
  | 'create_conversation'
  | 'switch_conversation'
  | 'restore_conversation'
  | 'rename_conversation'
  | 'delete_conversation'
  | 'draft_update'
  | 'attach_file'
  | 'remove_attachment'
  | 'setup_check_key'
  | 'setup_cancel'
  | 'mcp_catalog'
  | 'mcp_preview'
  | 'mcp_connect'
  | 'reveal_path'
  | 'pick_attachment'
  | 'attach_dropped_file'
  | 'set_chat_model'
  | 'refresh_account'
  | 'refresh_account_box'
  | 'delete_account'
  | 'printer_action'
  | 'printer_instructions'
  | 'printer_opening'
  | 'filament_instructions'
  | 'shell_action'
  | 'project_instructions'
  | 'skills'
  | 'report_error'
  | 'settings_catalog_request'
  | 'settings_action'
  | 'save_proposal'
  | 'undo_receipt'
  | 'setup_remove_key'
  | 'local_find'
  | 'local_check'
  | 'local_cancel'
  | 'local_remove'
  | 'account_sign_in'
  | 'account_check'
  | 'account_cancel'
  | 'account_email'
  | 'account_send_code'
  | 'account_code'
  | 'account_password'
  | 'account_reopen'
  | 'account_open_link'
  | 'preferences_action';

export type HostMessageType =
  | 'hello_ack'
  | 'hello_reject'
  | 'state'
  | 'conversations_updated'
  | 'context'
  | 'appearance'
  | 'agent_status'
  | 'message_added'
  | 'assistant_started'
  | 'assistant_delta'
  | 'assistant_completed'
  | 'assistant_failed'
  | 'assistant_stopped'
  | 'tool_activity'
  | 'bridge_error'
  | 'attachment_updated'
  | 'file_dropped'
  | 'setup_status'
  | 'mcp_catalog'
  | 'mcp_preview'
  | 'mcp_status'
  | 'change_added'
  | 'work_updated'
  | 'reveal_item'
  | 'model_catalog'
  | 'chat_model'
  | 'printer_session'
  | 'settings_catalog'
  | 'confirm'
  | 'setup_keys'
  | 'local_status'
  | 'account_status'
  | 'account'
  | 'account_box'
  | 'account_deleted'
  | 'preferences';

// A file let go on the page that the app kept the web view from opening, at
// a point in page pixels. The page answers attach_dropped_file with the
// dropId when the point is on the message box.
export interface FileDroppedPayload {
  dropId: string;
  x: number;
  y: number;
}

// A question the host asks before an action it cannot take back, drawn as
// the design system's Confirmation dialog: a calibration that saves and
// closes the open project. The answer goes back with its requestId.
export interface ConfirmPayload {
  requestId: string;
  title: string;
  body: string;
  confirm: string;
  cancel: string;
}

export interface Envelope<T = unknown> {
  protocol: string;
  version: number;
  id: string;
  type: string;
  correlationId?: string;
  sessionId?: string;
  revision?: number;
  payload: T;
}

// 'note' is the host's own voice: a short factual line the native shell posts
// when it changes something the reader should see in the thread (a filament
// change, for example). It is never a turn -- no reply follows it, and the host never
// sends it to the model -- so it renders as a plain line, not a bubble.
export type MessageRole = 'user' | 'assistant' | 'note';
export type MessageStateName = 'complete' | 'streaming' | 'failed' | 'stopped';
export type AgentStatus = 'ready' | 'unavailable';
export type Appearance = 'light' | 'dark';

export interface AgentErrorInfo {
  code: string;
  message: string;
  retryable: boolean;
}

export interface WireMessage {
  id: string;
  role: MessageRole;
  state: MessageStateName;
  text: string;
  attempt: number;
  clientMessageId?: string;
  inReplyTo?: string;
  // The host's stamp when the message was stored, RFC 3339. Absent from
  // messages of documents written before it was sent; the thread then draws
  // a turn's activity line without its elapsed time.
  createdAt?: string;
  error?: AgentErrorInfo;
  // The gateway refused it for want of credits: its words are back in the
  // message box, and the thread leaves it out.
  returned?: boolean;
  attachments?: string[]; // sent attachment IDs, resolved against StatePayload.attachments
  swatch?: string; // notes: a colour, '#RRGGBB', that leads the line
  // Notes: what the app knows once a file the person brought in has loaded.
  // The model reads it; the page draws it only as a card, when the Agent
  // could not speak about it (fileReportCard).
  fileReport?: FileReport;
  fileReportCard?: boolean;
  // Notes: the failed work entry this note tells the model about. The page
  // draws the entry, so it draws nothing for the note.
  failedWork?: string;
  // Notes: a failure the person saw in one of OrcaSlicer's own windows, such
  // as a send the send window says failed. The page draws nothing for it.
  shownInWindow?: boolean;
  // User messages sent from a print-issue bubble on the canvas: the issue,
  // its target and the freshness of the evidence, for the model. The page
  // draws the message's text and nothing from here.
  issueContext?: unknown;
  // Notes: the receipt for a preset the person saved from a proposal, which
  // the page draws in place of the text (the text is for the model).
  // undo: whether Undo can take the save back; undone: it did.
  receipt?: { name: string; detail: string; actionId: string; undo?: { base: string; label: string; newCopy: boolean }; undone?: boolean };
}

// Raw words shown or scheduled by Orca during opening, and the app's answer
// when there was a dialog. An empty answer belongs to a notification or error.
export interface OrcaMessage {
  source?: 'dialog' | 'notification' | 'error' | 'app';
  title: string;
  text: string;
  buttons: ('ok' | 'yes' | 'no' | 'cancel')[];
  answer: 'ok' | 'yes' | 'no' | 'cancel' | '';
  recognized?: false; // present only for a dialog the app did not know how to answer
}

interface LoadSelectedSetup {
  printerPreset: string;
  filamentPreset: string;
  processPreset: string;
  printerOrigin: string;
  filamentOrigin: string;
  processOrigin: string;
  materialType?: string;
}

export interface FileReport {
  startedBy: 'agent' | 'user';
  projectOpened: boolean;
  projectPath?: string;
  uiLanguage?: string;
  loads: { files: string[]; withSettings: boolean }[];
  // bedMm: the printable area's width and depth and the printable height.
  setupPrinters?: { name: string; model: string; nozzleMm: number; bedMm?: [number, number, number] }[];
  setupPrintersTruncated?: boolean;
  selectedPrinterBedMm?: [number, number, number];
  connectedPrinter?: string;
  messages: { items: OrcaMessage[]; truncated: boolean };
  loadFacts?: {
    settingsOutcome: 'applied' | 'geometry_only' | 'not_applied' | 'not_applicable';
    selectedSetupBefore: LoadSelectedSetup;
    selectedSetupAfter: LoadSelectedSetup;
    selectedSetupChange: Partial<Record<'printerPreset' | 'filamentPreset' | 'processPreset', { from: string; to: string }>>;
  };
  details?: Record<string, { value: string; provenance: 'project_file' }>;
  objects: { items: LoadedObject[]; truncated: boolean };
  // What each loaded 3MF states about itself.
  fileFacts?: {
    file: string;
    application?: string;
    madeFor?: { printerModel?: string; nozzleMm?: number };
    filaments?: { type: string; colour: string }[];
  }[];
  truncated: boolean;
}

// A loaded object, with what the app checked about it.
interface LoadedObject {
  objectId: string;
  name: string;
  sizeMm: [number, number, number];
  placedOnBed?: boolean;
  fitsSelectedBed?: boolean;
  fitsSetupPrinters?: string[];
  mesh?: { triangles: number; shells: number; openEdges: number; repairedErrors: number; unitsSuspicion?: 'inches' | 'meters' };
  customized?: string[];
}

// How a file entered the composer.
export type AttachmentSource = 'picker' | 'drop' | 'clipboard' | 'project';

// What the composer's + menu asks the host's own file dialog for, when the
// host has the native_file_picker capability: one kind, filtered by the host
// to the extensions it files under that kind.
export type AttachmentPickKind = 'image' | 'model' | 'gcode' | 'pdf';

// A chat's provider, model and thinking level (model_choice capability). An
// empty effort means the model's own default.
export interface ChatModelChoice {
  provider: string;
  model: string;
  effort: string;
  // The provider's name, sent only for a chat whose provider is no longer set
  // up: the model list, which names every other provider, has none of it.
  providerLabel?: string;
}

export interface ModelOptionInfo {
  id: string;
  label: string;
  // Levels the model accepts, lowest first; empty when it has none.
  efforts: string[];
  defaultEffort?: string;
  // An account's models only: its tier ('basic' reads "Standard"), what a
  // message costs, and false where it cannot see pictures.
  tier?: string;
  credits?: number;
  images?: boolean;
}

// One lot of credits in GET /account, with what is left and what it started as.
export interface CreditLot {
  kind: string;
  credits: number;
  granted: number;
  expires_at: string | null;
}

// One row of the account's usage table: a chat's messages on one day, or a
// print report and what it earned. The gateway never sees a chat's title, so
// a chat's row names it by its id; the app keeps the titles.
export type CreditActivity =
  | { date: string; chat_id: string | null; tier: 'basic' | 'expert'; messages: number; credits: number }
  | { date: string; kind: 'report'; title: string; credits: number };

// The part of the account's answer the message box and Account read. Dates
// are the gateway's days, YYYY-MM-DD.
export interface CreditAccount {
  credits: { total: number; lots: CreditLot[] };
  plan: {
    id: string;
    name: string;
    renews_at: string | null;
    // When a cancelled plan ends; renews_at is null then. Missing from
    // servers before it.
    ends_at?: string | null;
    unlimited_basic: boolean;
    // The plan's price as a finished sentence, "$20 a month.": the app shows
    // the server's words and has no price of its own. Missing from servers
    // before it.
    price_line?: string;
  } | null;
  // What Delete account's confirmation says: which plan ends and which
  // credits go. Missing from servers before it.
  delete_warning?: string;
  v1_subscription: { plan_id: string; cents: number; period: 'month' | 'year' } | null;
  usage_30d: {
    credits: number;
    // Only days with a charge.
    days: { date: string; credits: number }[];
    // Newest first.
    activity: CreditActivity[];
  };
}

export interface ProviderModelsInfo {
  id: string;
  label: string;
  defaultModel: string;
  state: 'loading' | 'ready' | 'failed';
  models: ModelOptionInfo[];
  // The server's words when it no longer serves this release of the app.
  updateMessage?: string;
  // For the model on this computer, the app that runs it ('Ollama').
  runtime?: string;
}

export interface ModelCatalogPayload {
  defaultProvider: string;
  providers: ProviderModelsInfo[];
}

// The host's classification of an attachment. Model/project files go through
// Orca's native importer and reach the Agent as a native summary, never as
// decoded bytes; unknown/unsupported binaries are rejected visibly.
export type AttachmentKind =
  | 'text'
  | 'image'
  | 'svg'
  | 'pdf'
  | 'gcode'
  | 'model'
  | 'unsupported';

// Lifecycle of one attachment. 'staged' is in the composer but not yet sent;
// 'sent' belongs to a durable user message; 'error' failed to decode/store.
export type AttachmentState = 'staged' | 'sent' | 'error';

export interface AttachmentInfo {
  id: string;
  name: string; // original file name (display only)
  kind: AttachmentKind;
  mime: string;
  sizeBytes: number;
  source: AttachmentSource;
  state: AttachmentState;
  // Host-decoded preview, present where the kind supports it and the blob is
  // within the inline cap. Reconstructed from native state after a reload.
  previewText?: string; // text/gcode/svg source, truncated
  previewDataUrl?: string; // image thumbnails
  // A native, non-binary description of an imported model for Agent context.
  summary?: string;
  error?: { code: string; message: string };
}

// Where a credential check has got to. 'verified' means the provider
// answered and the Agent is being connected.
export type SetupPhase = 'idle' | 'checking' | 'verified' | 'error';

export interface SetupStatusPayload {
  phase: SetupPhase;
  provider?: string;
  elapsedMs?: number;
  error?: AgentErrorInfo;
}

// A provider with a stored key, as the host describes it: never the key, only
// its hint ("sk-ant-…a3F9", its known start and last 4 characters), and
// whether the provider refused that key in this session.
export interface SavedKeyInfo {
  provider: string;
  hint: string;
  rejected: boolean;
  // The signed-in email, for the JusPrin account ('jusprin'), whose
  // credential is a sign-in rather than a key.
  account?: string;
}

// Where a JusPrin sign-in has got to (cloud_account capability). 'browser'
// waits for the person on Google's page at `url`; 'email' is the email
// sign-in inside the page, at the step `email` says (account_email
// capability); 'checking' asks the server about the account. `expired` says
// the stored sign-in has ended.
export interface AccountStatusPayload {
  phase: SignInPhase;
  url?: string;
  email?: SignInEmailStep;
  expired?: boolean;
  error?: AgentErrorInfo;
}

// The model on this computer that is set up (local_model capability): the
// address it answers at, as the person sees it (no http://), its name, the
// app that runs it ('Ollama', 'LM Studio', or '' when the app could not
// tell), and whether it reads pictures.
export interface LocalModelInfo {
  address: string;
  model: string;
  runtime: string;
  images: boolean;
  // The output limit the person set, in tokens; left out when they set none.
  maxOutputTokens?: number;
}

export interface SetupKeysPayload {
  keys: SavedKeyInfo[];
  local?: LocalModelInfo;
}

// One model the app at an address has; tools and images are left out when
// the app does not say.
export interface LocalModelChoice {
  id: string;
  tools?: boolean;
  images?: boolean;
}

// Where setting up a model on this computer has got to. 'models' carries
// what a find gave; 'verified' says the checked model is stored.
export interface LocalStatusPayload {
  phase: 'idle' | 'finding' | 'models' | 'checking' | 'verified' | 'error';
  address?: string;
  runtime?: string;
  models?: LocalModelChoice[];
  model?: string;
  elapsedMs?: number;
  error?: AgentErrorInfo;
}

export interface McpToolInfo {
  id: string;
  name: string;
  subtitle?: string;
  detected: boolean;
  cli: boolean;
  text: string;
  configPath?: string;
}

export interface McpCatalogPayload {
  tools: McpToolInfo[];
  liveUrl?: string;
  helperPresent: boolean;
  startupError?: string;
}

export interface McpPreviewPayload {
  toolId: string;
  path: string;
  // Absent when the file has no JusPrin entry yet. The host omits the field
  // rather than sending a serialised null, so "nothing there yet" stays
  // distinguishable from a real entry the user should read.
  previous?: string;
  next: string;
  root: string;
}

export interface McpStatusPayload {
  phase: 'idle' | 'writing' | 'saved' | 'error';
  toolId?: string;
  backup?: string;
  diagnostic?: string;
  error?: AgentErrorInfo;
}

// Time and material for one plate's current slice. Null whenever that plate
// holds no valid slice result: OrcaSlicer has no background slicing, so there
// is no honest estimate before Slice and the card omits the row rather than
// showing a zero. materialCost is null on its own whenever the filament
// profile carries no price, which is the default.
export interface SliceEstimateInfo {
  printTimeSeconds: number;
  materialGrams: number;
  materialCost: number | null;
  timeAvailable?: boolean;
  materialAvailable?: boolean;
}

// One setting whose value in force differs from the preset it came from, as
// the setup page lists it.
export interface PresetDeltaInfo {
  key: string;
  label: string;
  preset: string;
  value: string;
  // Which preset the setting belongs to, and that preset's full name.
  presetType: 'process' | 'filament' | 'printer';
  presetName: string;
  // "0 → 8 mm": the change as the host's formatter writes it, from the
  // setting's own type, unit and choice labels. Absent when the formatter
  // has nothing to say; the page then shows the raw pair above.
  display?: string;
  // Where the setting sits in OrcaSlicer's settings tabs. Absent when
  // OrcaSlicer files the setting under no group.
  page?: string;
  group?: string;
}

// What the estimate is worth right now. The number is kept in all three: a
// slice in flight or invalidated does not make the last honest figure
// worthless, and blanking it kills the comparison the reader is making.
export type EstimateStatus = 'current' | 'recomputing' | 'stale';

// The settings in force for the printable objects on one plate, read from
// OrcaSlicer on the GUI thread. Every value is the raw serialized config value
// under its stable key; wording is the card's job. `coverage` says how far a
// single value can be trusted: exact for the whole plate, mixed across
// objects, local when a modifier, part, height range or paint overrides it
// somewhere, unavailable when nothing printable defines it.
export interface AppliedSetupInfo {
  version: number;
  plateId: string;
  printableObjects: number;
  spiralMode: boolean;
  variableLayerHeight: boolean;
  // Names of the printable objects, in the order `object` indexes them.
  objects: string[];
  localOverrides: {
    object?: number;
    target: string;
    kind: string;
    // Empty for a customization with no setting of its own: paint, a blocker.
    key: string;
    value: string;
    // The setting's name and its value as the host's formatter writes it.
    // Absent for a customization OrcaSlicer defines no setting for.
    label?: string;
    display?: string;
  }[];
}

// -- The All settings panel ----------------------------------------------------
// Every setting in force, in answer to settings_catalog_request (all_settings
// capability): the process and printer presets' settings and each filament
// slot's, under the page and group OrcaSlicer's settings tabs file them
// under; each plate's own settings; and each object's customizations. Values
// are the host's formatter's wording beside OrcaSlicer's raw serialization.

export interface CatalogSettingInfo {
  key: string;
  label: string;
  page: string;  // Quality, Strength, Speed, Support, Others, ...; empty when the tab does not index it
  // The label, pageLabel, group and displays are in the app's language;
  // page stays English, for the panel to compare.
  pageLabel?: string;
  group: string; // the option group within the page
  value: string;
  display: string;
  // Set when the value differs from the saved preset: the preset's own value.
  preset?: string;
  presetDisplay?: string;
  // A filament's override of a printer setting that is not set, so the
  // printer's value (inheritedDisplay) is in force.
  inherited?: boolean;
  inheritedDisplay?: string;
}

export interface CatalogPresetInfo {
  name: string;
  settings: CatalogSettingInfo[];
}

export interface CatalogFilamentInfo {
  slot: number; // 1-based
  preset: string;
  material: string;
  colour: string; // "#RRGGBB", empty when the project names none
  settings: CatalogSettingInfo[];
}

export interface CatalogPlateInfo {
  id: string;
  name: string;
  active: boolean;
  bedType: string; // the plate type it prints with: its own, else the project's
  ownBedType: boolean;
  // The filament keys that hold the bed temperature for that plate type.
  bedTempKey: string;
  bedTempInitialKey: string;
  own: CatalogSettingInfo[]; // the settings the plate sets itself
}

export interface CatalogOverrideInfo {
  target: string; // "object" or "object / volume"
  kind: string;   // object, modifier, part, height range, support blocker, ... painting
  key: string;    // empty for a customization with no setting of its own
  value: string;
  label?: string;
  display?: string;
  // What the panel's object view offers under the row: clearing the
  // object's own value, or removing the blocker or enforcer it is. Absent
  // where it offers nothing.
  action?: OwnSettingAction;
}

export type OwnSettingAction = 'use_project_value' | 'remove';

// A press on one of the object view's links (settings_actions capability),
// naming the row as the catalog listed it. A refusal comes back as
// bridge_error; the new table follows the context revision.
export interface SettingsActionPayload {
  sessionId: string;
  objectId: string;
  action: OwnSettingAction;
  kind: string;
  target: string;
  key: string;
  value: string;
}

export interface CatalogObjectInfo {
  id: string;
  name: string;
  plateId?: string;
  overrides: CatalogOverrideInfo[];
}

export interface SettingsCatalogPayload {
  available: boolean; // false for a non-FFF printer
  process: CatalogPresetInfo;
  printer: CatalogPresetInfo;
  filaments: CatalogFilamentInfo[];
  plates: CatalogPlateInfo[];
  objects: CatalogObjectInfo[];
}

export interface SetupIdentityInfo {
  printer: string;
  nozzles: number[];
  plateType: string;
  filaments: { preset: string; material: string }[];
}

export interface PrinterReviewInfo {
  observed?: { connection?: string; observedAt?: string };
  mismatches: { what: string; configured: string; observed: string; source: 'device' | 'user_confirmed' }[];
  confirmedFacts?: { fact: string; confirmedAt: string }[];
}

export interface WorkspaceContext {
  sessionId: string;
  revision: number;
  projectName: string;
  projectDirty: boolean;
  // `process` is the preset the setting deltas are measured against, so it is
  // the name the setup card shows; `preset` is the machine and `filament` slot
  // 1's filament. Empty for a non-FFF printer, which has no process preset.
  printer: { preset: string; filament: string; process: string };
  plates: {
    id: string;
    name: string;
    active: boolean;
    sliced: boolean;
    estimate: SliceEstimateInfo | null;
    estimateStatus: EstimateStatus;
    // Which of the user's actions invalidated the slice, when it is known.
    // Empty otherwise: the card says nothing rather than attributing the loss
    // to something the reader did not do.
    invalidatedBy: string;
    // Why the plate's last slice did not succeed: OrcaSlicer refused it or the
    // run failed. Absent once the plate slices.
    sliceFailure?: {
      kind: 'refused' | 'failed';
      severity: 'blocker' | 'warning';
      message: string;
      setting?: string;
      objectId?: string;
    };
    objects: { id: string; name: string; instances: number; selected: boolean }[];
    // A calibration test's steps, while the plate's print holds them.
    calibration?: { test: string; method?: string; start: number; end: number; step: number };
  }[];
  selection: { status: 'none' | 'objects' | 'unsupported'; objectIds: string[] };
  history: { canUndo: boolean; canRedo: boolean };
  presetDeltas: PresetDeltaInfo[];
  // Null when the host could not read them.
  appliedSetup: AppliedSetupInfo | null;
  setupIdentity: SetupIdentityInfo | null;
  printerReview: PrinterReviewInfo | null;
  // ISO 4217 code from the machine's regional settings, empty when the OS does
  // not say. OrcaSlicer itself has no currency concept, so this is the only
  // thing that says what a cost is denominated in.
  currency: string;
  // Present when this is a calibration project: what it calibrates, and once
  // the test is made, the test. A test whose plate no longer holds its steps
  // was reopened (board 7).
  calibration?: { startedFrom: string; filament: string; printer: string; symptom: string; test?: string; method?: string;
    start?: number; end?: number; step?: number; generatedAt?: string; result?: string; savedAs?: string };
  // The card's chat's own records, which the host adds to the workspace for
  // the card: they are never saved with a checkpoint's summary.
  // The agent's restatement of what this chat asked the setup to be, in the
  // user's words. Empty until the agent records one.
  setupIntent: string;
  // How the agent means to print, in a few words: the headline of the plan
  // it pinned with setup_record. Empty until it pins one.
  planHeadline: string;
  // Whether the project moved on since the plan was recorded: the app marks
  // it after an edit that was not the agent's own (a hand edit, an import,
  // Undo, a restore), with that edit's label as the reason. Recording the
  // plan again clears it; nothing else does. Absent from older hosts.
  planValidity?: 'current' | 'needs_reassessment';
  planInvalidatedBy?: string;
}

// Lifecycle of one native tool action. Terminal states are 'succeeded',
// 'failed', and 'cancelled'; a stale action arrives as
// state 'failed' with error code 'stale_workspace' ('stale_revision' in chats
// saved before the codes were unified).
export type ToolStateName =
  | 'running'
  | 'succeeded'
  | 'failed'
  | 'cancelled';

export type ActionClassName = 'read_only' | 'mutation' | 'destructive';

// Work the application ran outside the chat: a slice, an arrange, an export.
// Saved with the project at the place in the timeline where it started
// (`afterId`), and completed in place. `interrupted` is an entry that was
// still running when its project was closed.
export type WorkStateName = 'running' | 'done' | 'cancelled' | 'failed' | 'interrupted';

export interface WorkInfo {
  seq: number;
  id: string;
  startedAt: string;
  endedAt: string;
  kind: string; // slice | job | export | upload | download
  title: string;
  state: WorkStateName;
  detail: string;
  conversationId: string;
  afterId: string; // the conversation item it follows; empty before the first
  cancellable: boolean;
  progress?: { current: number; total: number }; // only while running; total 0 = not known
}

export interface ToolActivityInfo {
  actionId: string;
  correlationId: string; // assistant message or external adapter request
  source?: 'agent' | 'mcp'; // absent in older native builds: in-app Agent
  server: string;
  tool: string;
  title: string;
  arguments: Record<string, unknown>;
  actionClass: ActionClassName;
  sessionId: string;
  expectedRevision: number;
  state: ToolStateName;
  progress: { current: number; total: number };
  result?: Record<string, unknown>;
  // details: the code's own fields (suggestions, the allowed values…), as
  // the host and the project record keep them; absent in older records.
  error?: { code: string; message: string; details?: Record<string, unknown> };
  // A settings preview that saves a preset, from the project chat's Agent:
  // the card the person saves it from (ProposalCard).
  proposal?: Proposal;
  // The apply a Save preset started: the preview's action id.
  approves?: string;
}

export interface Proposal {
  title: string;
  rows: { icon: string; text: string }[];
  save: string;
  other?: string; // the other choice, which the person sends as their reply
  receipt: string;
  // The host no longer holds the preview it would save (the project was
  // reopened or the app restarted): the card says it was not saved.
  closed?: boolean;
}

// A call that did not run because the project changed after it was made.
export function isStale(activity: ToolActivityInfo): boolean {
  const code = activity.error?.code;
  return activity.state === 'failed' && (code === 'stale_workspace' || code === 'stale_revision');
}

export interface ConversationInfo {
  id: string;
  title: string;
  createdAt: string;
  updatedAt?: string;
  preview?: string;
}

// One entry of the change log: an edit the workspace reported, stored raw.
// The page merges consecutive identical edits into one row for display.
//   step     a real undo step; label is OrcaSlicer's step name, maybe empty
//   undo     label is the step undone;  redo: the step redone
//   setting  label is the setting's name; from/to are its two values as a
//            person reads them ("Outer brim only", "8 mm"); preset is the
//            preset it was edited in
//   preset   a whole preset was switched; label is the new preset
//   restore  the model and settings were restored from an earlier saved version
export type ChangeKind = 'step' | 'undo' | 'redo' | 'setting' | 'preset' | 'restore';

export interface ChangeInfo {
  seq: number;
  createdAt: string;
  kind: ChangeKind;
  actor: 'person' | 'agent';
  // An agent edit made by an external tool through the MCP server, not by the
  // in-app Agent. Absent from entries logged before the two were told apart.
  external?: boolean;
  // External only: the MCP client's name for itself ("Claude Code"). Absent
  // when the client gave none, and from entries logged before it was kept.
  client?: string;
  label: string;
  location?: string;
  from?: string;
  to?: string;
  preset?: string;
  // Setting only: the config key, because labels are not unique. Absent from
  // entries logged before the card ordered its rows by them.
  key?: string;
  conversationId: string;
  afterId: string; // the message or tool activity it follows; '' before the first
}

export interface RestorePointInfo {
  changeSeq: number;
  versionId: string;
}

// One time a G-code left the project: an export to a file or a send to a
// printer. The chat draws it as one line after the item it followed.
export interface GcodeMarkerInfo {
  id: string; // the destination's id
  seq: number;
  kind: 'export' | 'send';
  at: string;
  conversationId: string;
  afterId: string;
  hash: string; // the G-code's full hash
  plateIndex: number;
  plateName: string;
  fileName: string; // export: the file's name
  printerName: string; // send: the printer's own name
}

// -- The printer panel ------------------------------------------------------
// One session of the temporary printer task chat: the picture cards the thread
// draws, and the facts the model's instructions state. Every word the panel
// shows is made on the page. Absent on every host that is showing the
// project's own conversation.

export interface PrinterSpoolInfo {
  name: string;
  material: string;
  colour?: string; // "#RRGGBB"
}

export interface PrinterCardInfo {
  catalogId: string;
  name: string; // brand and model
  // The same name in its two parts, so the card can set the brand above the
  // model. Optional: the card shows `name` alone until the app sends both.
  brand?: string;
  model?: string;
  buildVolume: string; // "180 × 180 × 180 mm"
  picture: string; // data URL, empty when the profile ships no picture
}

export interface NetworkPrinterInfo {
  name: string;
  serial: string;
  online: boolean;
  // What kind of printer it is ("Bambu A1"). Optional: left out of the row
  // until the app reports it.
  model?: string;
}

// A card in the thread, anchored after the message it belongs to, in the same
// way tool activity and history entries are. Two have something to tap: Undo
// on the 'added' receipt and Install on the 'plugin' notice.
export interface PrinterBlock {
  id: string;
  seq: number;
  afterMessageId: string;
  // 'plugin': Bambu's network plug-in is missing, so a Bambu Lab printer
  // cannot be reached.
  kind: 'tip' | 'network' | 'printers' | 'added' | 'plugin';
  printers?: PrinterCardInfo[] | NetworkPrinterInfo[];
  // 'added': the printer printer_add just saved, as it was saved.
  printer?: AddedPrinterInfo;
  // 'added': Undo removed it again.
  removed?: boolean;
  // 'plugin': the plug-in has been installed since.
  installed?: boolean;
}

export interface AddedPrinterInfo {
  name: string;
  nozzle: number; // mm
  // What kind of printer was saved ("Bambu A1"). Optional: the receipt shows
  // the nozzle alone until the app reports it.
  model?: string;
}

// The filament chat's facts, which its instructions state
// (filamentInstructions.ts): one filament preset, by name.
export interface FilamentSessionPayload {
  kind: 'filament';
  slot: number; // 1-based, as the person reads it
  preset: string;
  shown: string; // what the header calls it
  material: string;
  stock: boolean; // the settings OrcaSlicer comes with, saved only as a copy
  copyName?: string; // the copy a change to a stock filament is saved as
}

// Printer › Import printers from OrcaSlicer…'s window (canvas boards
// orca-import-02 to 05): an OrcaSlicer folder's printers, with the ones
// JusPrin has marked, and once imported, what became of each preset.
export interface OrcaImportPayload {
  kind: 'orca_import';
  app: string; // the app it imports from, as the window names it: "OrcaSlicer" or "JusPrin 1"
  // no_folder: none beside JusPrin's; no_printers: a folder with none in it.
  screen: 'found' | 'nothing_new' | 'no_folder' | 'no_printers' | 'imported';
  folder?: string; // where it looked, under ~ when in the home folder
  printers?: { name: string; already: boolean }[];
  newPrinters?: number;
  // The new filaments and processes an import copies, by name.
  filaments?: string[];
  processes?: string[];
  // What an import would skip, each with its reason (imported is false).
  skipped?: OrcaImportLine[];
  result?: OrcaImportLine[];
  error: string;
}

export interface OrcaImportLine {
  kind: 'printer' | 'filament' | 'process';
  name: string;
  renamedTo: string; // the name it was imported under, when its own was taken
  imported: boolean;
  reason: string; // why it was not imported, and what to do, as a sentence
}

export type PreferencesSection = 'account' | 'agent' | 'appearance' | 'view3d' | 'projects' | 'updates';
export type DragAction = 'none' | 'pan' | 'rotate';

// What the Preferences window shows, read by the app from the settings
// OrcaSlicer's own dialog keeps; sent as the state's session and again, as
// `preferences`, after every change.
export interface PreferencesPayload {
  kind: 'preferences';
  // Where the window was opened; the page goes there once, on load.
  section: PreferencesSection;
  // Opened for one task (first run's key or AI tool door): the page closes
  // the window once a key is verified or Done is pressed on an AI tool.
  closeWhenDone?: boolean;
  agent: {
    // The provider a new chat talks to, and those it can be: each with a key
    // stored, and with the one model the app uses for it for now.
    newChatProvider: string;
    newChatChoices: { provider: string; model: string; label: string }[];
  };
  appearance: {
    language: string;
    languages: { code: string; name: string }[];
    theme: 'light' | 'dark';
    units: 'mm' | 'in';
    // The stored language's name when JusPrin is still running in another:
    // it takes effect at the next start. Null when nothing waits on one.
    restartFor: string | null;
  };
  view3d: {
    navigation: 'mouse' | 'touchpad';
    zoomToPointer: boolean;
    reverseZoom: boolean;
    freeCamera: boolean;
    leftDrag: DragAction;
    middleDrag: DragAction;
    rightDrag: DragAction;
  };
  projects: {
    versionsFolder: string;
    downloadPath: string;
    // File and link associations exist on Windows only.
    associations: boolean;
    open3mf: boolean;
    openModels: boolean;
    openLinks: boolean;
  };
  updates: {
    // JusPrin's own version, not OrcaSlicer's.
    version: string;
    // What JusPrin's update check knows. 'store': a Microsoft Store install,
    // which the Store updates; JusPrin does not check.
    status: 'notChecked' | 'checking' | 'upToDate' | 'available' | 'failed' | 'store';
    // The last successful check, in seconds since 1970; null when none.
    checked: number | null;
    // A newer version, with its release page, when it was published (ISO
    // 8601) and its release notes in Markdown; null when none is known.
    available: { version: string; url: string; published: string; notes: string } | null;
    // "New JusPrin versions": the daily check.
    checkUpdates: boolean;
    // "Report errors to the JusPrin team automatically": unexpected errors
    // go without the report dialog asking.
    reportErrors: boolean;
  };
}

export interface PrinterSessionPayload {
  mode: 'add' | 'change' | 'connect';
  // The printer the conversation is about; empty until one is added.
  printerName: string;
  blocks: PrinterBlock[];
  // The facts the model's instructions state (printerInstructions.ts).
  context: PrinterContext;
  // A printer credential the open connection call waits for. The page sends
  // the secret straight back to the printer session, never through chat.
  credentialRequest?: PrinterCredentialRequest;
  // The printer form, while it is open (printer_action manual_setup opens
  // it). Nothing in it is saved until form_finish.
  form?: PrinterFormInfo;
}

export interface PrinterFormInfo {
  // Every printer the form can set up, one entry per model.
  catalog: PrinterFormModel[];
  // Bambu Lab printers found on the network that are not set up yet, each
  // with the catalogue model it is.
  nearby: { deviceId: string; name: string; catalogId: string }[];
  // Why the last finish saved nothing; empty when it has not failed.
  error: string;
  // The options for the model and nozzle last asked about are being read.
  loading: boolean;
  options?: PrinterFormOptions;
}

export interface PrinterFormFilament {
  name: string;
  label: string;
  vendor: string;
  material: string;
  // Absent when it fits this printer; otherwise the printers its profile
  // names, by model name (["Prusa CORE One", "Prusa XL"]), empty when it
  // names none. The page words the sentence.
  madeFor?: string[];
  // A person's own preset: the preset it was saved from.
  base?: string;
}

export interface PrinterFormModel {
  id: string;
  vendorId: string;
  brand: string;
  model: string;
  nozzles: number[]; // mm, ascending
}

// What OrcaSlicer offers for one model and nozzle (form_options).
export interface PrinterFormOptions {
  catalogId: string;
  nozzle: number;
  // Empty when OrcaSlicer offers no plate choice for this printer.
  plates: { type: number; label: string }[];
  defaultPlate: number;
  // Compatible filament presets, one per shown name, by name.
  filaments: PrinterFormFilament[];
  // The chosen brand's and OrcaSlicer's library filaments that do not fit
  // this printer; picking one saves a copy for it.
  others: PrinterFormFilament[];
  // The person's own filament presets; those with madeFor do not fit, and
  // picking one saves a copy for this printer.
  own: PrinterFormFilament[];
  suggested: string[]; // filament names the model's profile suggests
  defaultFilament: string; // may be empty
  error: string; // the profiles could not be read
}

// A box in the connect form (printer_host_connect's ask). The app knows the
// printer setting each fills; the page, its label and whether it is hidden.
export type PrinterFormField = 'apiKey' | 'accessCode' | 'serialNumber' | 'userName' | 'password' | 'printerOnServer';

export interface PrinterCredentialRequest {
  actionId: string;
  target: string;
  provider: 'bambu' | 'host';
  fields: PrinterFormField[];
  // The serial number the app got from the printer, once its search ends.
  serialNumber?: string;
}

export interface PrinterContext {
  // Add: every printer the panel can set up, as [catalogId, brand and model,
  // build volume], and what is on the network now.
  printers?: [string, string, string][];
  network?: { name: string; serial: string }[];
  // The printer the conversation is about, as it is now.
  printer?: {
    name: string;
    model: string;
    nozzle: number;
    nozzles: number[];
    spools: PrinterSpoolInfo[];
    connected: boolean;
    provider: 'bambu' | 'host';
    // Bambu's network plug-in is missing, so nothing can reach it yet.
    needsNetworkPlugin?: boolean;
    // One of OrcaSlicer's own printer profiles, selected in the project,
    // rather than a printer the person added, and the name a copy of it is
    // saved under.
    stock?: boolean;
    copyName?: string;
  };
}

export interface StatePayload {
  conversationBusy?: boolean;
  chatModel?: ChatModelChoice; // the active chat's, from hosts with model_choice
  agent: { status: AgentStatus };
  appearance: Appearance;
  conversations: ConversationInfo[];
  activeConversationId: string;
  viewedConversationId?: string;
  docRevision?: number;
  projectChatBlocked?: boolean;
  chatResume?: {
    status: 'active' | 'changed' | 'unchanged' | 'unavailable';
    savedAt?: string;
    versionId?: string;
    summary?: WorkspaceContext;
  };
  conversation: WireMessage[]; // messages of the viewed conversation
  streamingMessageId: string | null;
  toolActivities: ToolActivityInfo[];
  gcodeMarkers: GcodeMarkerInfo[];
  changes?: ChangeInfo[]; // absent from hosts without the change_log capability
  work?: WorkInfo[]; // absent from hosts without the work_log capability
  restorePoints?: RestorePointInfo[]; // committed model versions with an exact change boundary
  draft: string;
  attachments?: AttachmentInfo[]; // staged (composer) and sent (history) attachments
  context: WorkspaceContext;
  // the printer and filament chats, Preferences, and the Import from
  // OrcaSlicer and Import from JusPrin 1 window
  session?: PrinterSessionPayload | FilamentSessionPayload | PreferencesPayload | OrcaImportPayload;
  navigation?: { focused: boolean; returnLabel?: string }; // shell-owned full-screen project chat
}

export function isEnvelope(value: unknown): value is Envelope {
  if (typeof value !== 'object' || value === null) return false;
  const env = value as Record<string, unknown>;
  return (
    env.protocol === PROTOCOL_NAME &&
    typeof env.version === 'number' &&
    typeof env.id === 'string' &&
    typeof env.type === 'string'
  );
}
