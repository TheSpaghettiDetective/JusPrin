// Conversation transcript with stable scroll anchoring (decided 2026-10-28,
// the canvas's "Chat scrolling" board): the list follows new content while
// the reader is at the bottom, including when the thread itself gets shorter
// under a growing composer; scrolling up to reread holds the view, and
// answers and the app's own turns never move it. A message of the person's
// always scrolls to the bottom and follows again. While the bottom is out of
// view a round button over the thread's bottom edge jumps back to it.
//
// In the project chat a turn is one thread item: the person's message, one
// line for the tool work the Agent did in reply, then its words; the change
// log and the lines where a G-code left the project render after the turn
// they follow, in the order they happened. The printer panel keeps a card per
// call under the message that called it.

import { Fragment, ReactNode, useEffect, useLayoutEffect, useRef } from 'react';
import { useStickToBottom } from 'use-stick-to-bottom';
import {
  AttachmentInfo,
  ChangeInfo,
  WorkInfo,
  RestorePointInfo,
  FileReport,
  GcodeMarkerInfo,
  PrinterBlock,
  ToolActivityInfo,
} from '../bridge/protocol';
import { Message } from '../state/store';
import { AttachmentChip } from './AttachmentChip';
import { ChangeRows } from './ChangeRows';
import { chatTimestamp } from './ChatNavigation';
import { FileNotesCard } from './FileNotesCard';
import { MarkdownMessage } from './MarkdownMessage';
import { ToolActivityCard } from './ToolActivityCard';
import { TurnActivity } from './TurnActivity';
import { collapseWork, WorkCard } from './WorkCard';
import { GcodeMarker, MarkerActions } from './GcodeMarker';
import { PrinterBlockView } from './PrinterPanel';
import { ProposalCard } from './ProposalCard';
import { openChoices, splitChoices, withoutPartialChoices } from '../replyChoices';
import { plural, t } from '@lingui/core/macro';
import { Trans } from '@lingui/react/macro';

interface Props {
  messages: Message[];
  attachments: AttachmentInfo[];
  streamingMessageId: string | null;
  toolActivities: ToolActivityInfo[];
  gcodeMarkers: GcodeMarkerInfo[];
  // The project chat's markers link to the Print history; others draw none.
  markerActions?: MarkerActions;
  changes: ChangeInfo[]; // already filtered to this conversation
  work?: WorkInfo[]; // already filtered to this conversation
  onWorkCancel?: (id: string) => void;
  restorePoints?: RestorePointInfo[];
  onRevert?: (versionId: string) => void;
  onRetry: (messageId: string) => void;
  onToolCancel: (actionId: string) => void;
  // Save preset on a proposal card, by the preview's action id.
  onSaveProposal?: (actionId: string) => void;
  // Undo on a saved preset's receipt, by the receipt note's id.
  onUndoReceipt?: (messageId: string) => void;
  // The actions on a message the gateway refused for want of credits and,
  // when the chat runs on the JusPrin account, for an ended sign-in.
  creditActions?: { onGetMore: () => void; onSignIn?: () => void };
  // On a message the server refused because it no longer serves this release.
  onGetNewVersion?: () => void;
  // Sends a reply chip's text as the person's message.
  onSend: (text: string) => void;
  replyDisabled?: boolean;
  readOnly?: boolean;
  endNotice?: ReactNode;
  // The printer panel's own cards, each anchored after the message that drew
  // it, the way G-code markers are. Absent everywhere else, and its
  // presence is what makes this the printer panel's thread.
  printerBlocks?: PrinterBlock[];
  // Undo on an added printer's receipt, by block id.
  onUndoAdd?: (blockId: string) => void;
  // Install on the notice that Bambu's network plug-in is missing.
  onInstallPlugin?: () => void;
  // A surface's own card for one of its tool calls, in place of the generic
  // one; undefined keeps the generic card.
  renderActivity?: (activity: ToolActivityInfo) => ReactNode | undefined;
  // Whether any of the thread is scrolled out under what is pinned above it,
  // reported as it changes and as false when the thread goes away.
  onScrolledChange?: (scrolled: boolean) => void;
}

// What follows one conversation item: G-code markers and runs of changes, in
// seq order. Consecutive changes form one block, which draws as one group.
type TimelineBlock =
  | { kind: 'marker'; seq: number; marker: GcodeMarkerInfo }
  | { kind: 'changes'; seq: number; changes: ChangeInfo[] }
  | { kind: 'work'; seq: number; work: WorkInfo[] };

function timeline(markers: GcodeMarkerInfo[], changes: ChangeInfo[], work: WorkInfo[] = []): TimelineBlock[] {
  const items = [
    ...markers.map((marker) => ({ seq: marker.seq, marker, change: undefined, work: undefined })),
    ...changes.map((change) => ({ seq: change.seq, marker: undefined, change, work: undefined })),
    ...work.map((entry) => ({ seq: entry.seq, marker: undefined, change: undefined, work: entry })),
  ].sort((a, b) => a.seq - b.seq);
  const blocks: TimelineBlock[] = [];
  for (const item of items) {
    const previous = blocks[blocks.length - 1];
    if (item.change && previous?.kind === 'changes') previous.changes.push(item.change);
    else if (item.change) blocks.push({ kind: 'changes', seq: item.seq, changes: [item.change] });
    else if (item.work && previous?.kind === 'work') previous.work.push(item.work);
    else if (item.work) blocks.push({ kind: 'work', seq: item.seq, work: [item.work] });
    else blocks.push({ kind: 'marker', seq: item.seq, marker: item.marker! });
  }
  return blocks;
}

function TimelineBlocks({ blocks, restorePoints, onRevert, onWorkCancel, readOnly, markerActions }: {
  blocks: TimelineBlock[];
  markerActions?: MarkerActions;
  onWorkCancel?: (id: string) => void;
  readOnly?: boolean;
  restorePoints: RestorePointInfo[];
  onRevert?: (versionId: string) => void;
}) {
  return (
    <>
      {blocks.map((block) =>
        block.kind === 'marker' ? (
          <GcodeMarker key={`marker-${block.marker.id}`} marker={block.marker} actions={markerActions} />
        ) : block.kind === 'work' ? (
          collapseWork(block.work).map(({ work, times }) => (
            <WorkCard key={work.id} work={work} times={times} onCancel={onWorkCancel ?? (() => {})} readOnly={readOnly || !onWorkCancel} />
          ))
        ) : (
          <ChangeRows key={`changes-${block.seq}`} changes={block.changes} restorePoints={restorePoints} onRevert={onRevert} />
        ),
      )}
    </>
  );
}

// One thread item: a message and the Agent's replies to it. In the project
// chat every assistant message that answers the same person's message joins
// that message's turn, however many tool calls split the model's reply into
// messages. The printer panel keeps one item per message.
interface Turn {
  anchor: Message;
  replies: Message[];
}

// "Opened find_my_hollow.3mf as a new project · you · 12:16": the file that
// replaced the project, who opened it and when. A saved project reopening
// with its chat is not new: its note follows the chat's earlier messages.
function openedLine(message: Message, report: FileReport, isFirst: boolean): ReactNode {
  const files = report.loads.flatMap((load) => load.files);
  const name = (files[0] ?? '').split(/[\\/]/).pop();
  // TRN: who opened the file, between the file and the time ("Opened part.3mf · AI · 12:16").
  const who = report.startedBy === 'agent' ? t({ message: 'AI', comment: 'Who opened a file: the AI' })
    : t({ message: 'you', comment: 'Who opened a file: the person' });
  const text = [openedWhat(name, files.length - 1, isFirst), who, message.createdAt ? chatTimestamp(message.createdAt) : '']
    .filter(Boolean).join(' · ');
  return <div className="message note" role="status">
    <span className="note-text" title={text}>{text}</span>
  </div>;
}

// "Opened part.3mf and 2 more as a new project", with `more` the files
// after the first.
function openedWhat(name: string | undefined, more: number, isFirst: boolean): string {
  if (!name) {
    if (more > 0) return isFirst
      ? plural(more, { one: 'Opened a file and # more as a new project', other: 'Opened a file and # more as a new project' })
      : plural(more, { one: 'Opened a file and # more', other: 'Opened a file and # more' });
    return isFirst ? t`Opened a file as a new project` : t`Opened a file`;
  }
  if (more > 0) return isFirst
    ? plural(more, { one: `Opened ${name} and # more as a new project`, other: `Opened ${name} and # more as a new project` })
    : plural(more, { one: `Opened ${name} and # more`, other: `Opened ${name} and # more` });
  return isFirst ? t`Opened ${name} as a new project` : t`Opened ${name}`;
}

export function turnsOf(messages: Message[], perMessage: boolean): Turn[] {
  const turns: Turn[] = [];
  for (const message of messages) {
    const current = turns[turns.length - 1];
    if (!perMessage && current && message.role === 'assistant' && message.inReplyTo === current.anchor.id)
      current.replies.push(message);
    else turns.push({ anchor: message, replies: [] });
  }
  return turns;
}

export function MessageList({
  messages,
  attachments,
  streamingMessageId,
  toolActivities,
  gcodeMarkers,
  markerActions,
  changes,
  work = [],
  onWorkCancel,
  restorePoints = [],
  onRevert,
  onRetry,
  creditActions,
  onGetNewVersion,
  onToolCancel,
  onSaveProposal,
  onUndoReceipt,
  onSend,
  replyDisabled = false,
  readOnly = false,
  endNotice,
  printerBlocks,
  onUndoAdd,
  onInstallPlugin,
  renderActivity,
  onScrolledChange,
}: Props) {
  const attachmentsById = new Map(attachments.map((attachment) => [attachment.id, attachment]));
  // Only the chat's last reply can be retried, failed or stopped.
  const lastReplyId = [...messages].reverse().find((message) => message.role === 'assistant')?.id;
  // use-stick-to-bottom tells the person's scrolling from content growing
  // under them. It opens at the bottom at once and eases after the stream,
  // or jumps when the system asks for reduced motion.
  const motion = window.matchMedia?.('(prefers-reduced-motion: reduce)').matches ? 'instant' : undefined;
  const stick = useStickToBottom({ initial: 'instant', resize: motion });
  const { scrollRef, contentRef, scrollToBottom } = stick;

  const handleScroll = () => {
    const list = scrollRef.current;
    if (list) onScrolledChange?.(list.scrollTop > 0);
  };

  useEffect(() => () => onScrolledChange?.(false), [onScrolledChange]);

  // The library watches the content's height, not the thread's: a composer
  // growing a line makes the thread shorter, and while following, the bottom
  // stays in view.
  useEffect(() => {
    const list = scrollRef.current;
    if (!list) return;
    const observer = new ResizeObserver(() => {
      if (stick.state.isAtBottom) scrollToBottom('instant');
    });
    observer.observe(list);
    return () => observer.disconnect();
  }, [scrollRef, scrollToBottom, stick.state]);

  // The person's own message, typed, a reply chip or Ask AI, brings the
  // thread to the bottom and follows again, wherever they had scrolled to.
  const lastUserMessageId = [...messages].reverse().find((message) => message.role === 'user')?.id;
  const seenUserMessageId = useRef(lastUserMessageId);
  useLayoutEffect(() => {
    if (lastUserMessageId !== seenUserMessageId.current && lastUserMessageId) scrollToBottom(motion ?? {});
    seenUserMessageId.current = lastUserMessageId;
  }, [lastUserMessageId, motion, scrollToBottom]);
  const printerPanel = printerBlocks !== undefined;

  const activitiesOf = (messageId: string) => toolActivities.filter((activity) => activity.correlationId === messageId);
  const turns = turnsOf(messages, printerPanel);
  const messagesOf = (turn: Turn) => [turn.anchor, ...turn.replies];
  // A change, work entry or G-code marker follows a message or one of its
  // tool activities; all of them place it after that message's turn.
  const turnOfItem = new Map<string, string>();
  for (const turn of turns)
    for (const message of messagesOf(turn)) {
      turnOfItem.set(message.id, turn.anchor.id);
      for (const activity of activitiesOf(message.id)) turnOfItem.set(activity.actionId, turn.anchor.id);
    }
  // A save the person approved, and its Undo, change the setup; the receipt
  // says so, and draws in place of the change rows.
  const receipted = new Set([
    ...toolActivities.filter((activity) => activity.approves).map((activity) => activity.actionId),
    ...messages.filter((message) => message.receipt).map((message) => message.id),
  ]);
  const changesAfter = (turnId: string) =>
    changes.filter((change) => turnOfItem.get(change.afterId) === turnId && !receipted.has(change.afterId));
  const leadingChanges = changes.filter((change) => !turnOfItem.has(change.afterId));
  // Work keeps the place it started at: after the item that was last then,
  // so a message that arrived later reads below it.
  const workAfter = (turnId: string) => work.filter((entry) => turnOfItem.get(entry.afterId) === turnId);
  const leadingWork = work.filter((entry) => !turnOfItem.has(entry.afterId));
  const markersAfter = (turnId: string) => gcodeMarkers.filter((marker) => turnOfItem.get(marker.afterId) === turnId);
  const printerBlockViews = (messageId: string) =>
    (printerBlocks ?? [])
      .filter((block) => block.afterMessageId === messageId)
      .sort((a, b) => a.seq - b.seq)
      .map((block) => <PrinterBlockView key={block.id} block={block} onUndoAdd={onUndoAdd} onInstallPlugin={onInstallPlugin} />);
  const leadingMarkers = gcodeMarkers.filter((marker) => !turnOfItem.has(marker.afterId));

  // A message's bubble, or null for a tool-only reply that has nothing to
  // say. A file's load report is for the model: the person sees the card of
  // what OrcaSlicer said only when the Agent could not speak about it.
  // Otherwise the event that started the Agent's turn gets a row of its own
  // when the load replaced the project, as the Chat/System Line; an import
  // into the open project has its change row ("Import Object: …") already.
  const bubble = (message: Message, after?: ReactNode): ReactNode => {
    // A failure the chat already shows as a failed entry, or one OrcaSlicer's
    // own window showed: the note is the model's copy, and the model's reply
    // follows it.
    if (message.role === 'note' && (message.failedWork || message.shownInWindow)) return null;
    if (message.role === 'note' && message.fileReport) {
      if (message.fileReportCard) return <FileNotesCard report={message.fileReport} />;
      return message.fileReport.projectOpened ? openedLine(message, message.fileReport, messages[0]?.id === message.id) : null;
    }
    // Chat/Receipt: a preset the person saved from a proposal, in the same
    // words every time, from what the app saved. Undo takes the save back,
    // and the receipt stays to say so, as an added printer's does.
    if (message.role === 'note' && message.receipt) {
      const receipt = message.receipt;
      const removed = receipt.undone && receipt.undo?.newCopy;
      const preset = receipt.name;
      // Only a removed copy names it, and a copy always has its Undo.
      const earlier = removed ? receipt.undo!.label : '';
      return (
        <div className={receipt.undone ? 'printer-added printer-added-removed' : 'printer-added'} role="status">
          <span className="printer-notice-heading">
            <span className={`jp-icon jp-icon-${receipt.undone ? 'rotate-ccw' : 'check'}`} aria-hidden="true" />
            <span className="printer-added-caption">
              {removed ? <Trans>Removed: <span className="printer-added-name">{preset}</span></Trans>
                : receipt.undone ? <Trans>Undone: <span className="printer-added-name">{preset}</span></Trans>
                : <Trans>Saved: <span className="printer-added-name">{preset}</span></Trans>}
            </span>
          </span>
          {receipt.undone ? (
            <span className="printer-notice-body">
              {removed ? t`Deleted from your filaments. This test uses ${earlier} again.` : t`Its earlier values are back.`}
            </span>
          ) : (
            <span className="printer-added-detail">
              <small>{receipt.detail}</small>
              {receipt.undo && onUndoReceipt && !readOnly && (
                <button type="button" className="panel-link-button printer-added-undo" disabled={replyDisabled}
                  onClick={() => onUndoReceipt(message.id)}>
                  <Trans>Undo</Trans>
                </button>
              )}
            </span>
          )}
        </div>
      );
    }
    if (message.role === 'note')
      return (
        <div className="message note" role="status">
          {/* The colour a change landed on, drawn and never named: the
              app holds a colour as a value, not a word. */}
          {message.swatch && <span className="note-swatch" style={{ background: message.swatch }} aria-hidden="true" />}
          {/* One line; the whole of it stays in the tooltip. */}
          <span className="note-text" title={message.text}>{message.text}</span>
        </div>
      );
    // In the printer panel a photo is how the person says which printer
    // it is, or shows what changed: it draws inline, above any words as
    // their caption, rather than as a named file chip below them.
    const attached = (message.attachments ?? []).map((id) => attachmentsById.get(id)).filter((a): a is AttachmentInfo => !!a);
    const photos = printerPanel ? attached.filter((a) => a.kind === 'image' && a.previewDataUrl) : [];
    const otherAttachments = attached.filter((a) => !photos.includes(a));
    // The model often calls a tool with no words yet: its actual reply lands
    // in a later, separate message once it sees the tool's result. A bare,
    // empty bubble either mid-stream or once it settles reads as a
    // rendering bug, not a pause. The project chat's turn line names the
    // work instead; the printer panel names it here while streaming. Once
    // settled still empty, nothing is drawn. A failed or stopped turn
    // always still renders, so its error and Retry stay reachable.
    const emptyTurn =
      message.role === 'assistant' &&
      !message.text &&
      photos.length === 0 &&
      otherAttachments.length === 0 &&
      message.state !== 'stopped' &&
      !(message.state === 'failed' && message.error);
    const streaming = message.id === streamingMessageId;
    if (emptyTurn && printerPanel && streaming)
      return (
        // Chat/System Line: a quiet line of status while the model works.
        <div className="message assistant">
          <div className="printer-activity" role="status">
            <span className="jp-icon jp-icon-rotate-cw" aria-hidden="true" />
            <Trans>Working on it…</Trans>
          </div>
        </div>
      );
    if (emptyTurn) return null;
    const reply =
      message.role !== 'assistant'
        ? { body: message.text, choices: [] }
        : streaming
          ? { body: withoutPartialChoices(message.text), choices: [] }
          : splitChoices(message.text);
    const choices = !streaming && message.id === messages[messages.length - 1].id ? openChoices(messages) : [];
    return (
      <div className={`message ${message.role}`}>
        <div className="message-content">
          {photos.length > 0 && (
            <div className="message-photos">
              {photos.map((attachment) => (
                <img
                  key={attachment.id}
                  className="message-photo"
                  src={attachment.previewDataUrl}
                  alt={attachment.name || t`Photo`}
                />
              ))}
            </div>
          )}
          {reply.body &&
            (message.role === 'assistant' ? (
              <MarkdownMessage streaming={streaming}>{reply.body}</MarkdownMessage>
            ) : (
              <span>{reply.body}</span>
            ))}
          {choices.length > 0 && (
            <div className="reply-chips">
              {choices.map((choice) => (
                <button key={choice} type="button" className="reply-chip" disabled={replyDisabled}
                  onClick={() => onSend(choice)}>
                  {choice}
                </button>
              ))}
            </div>
          )}
          {otherAttachments.length > 0 && (
            <div className="message-attachments">
              {otherAttachments.map((attachment) => (
                <AttachmentChip key={attachment.id} attachment={attachment} />
              ))}
            </div>
          )}
          {after}
          {message.state === 'failed' && message.error && (
            <div className="message-failure">
              <div className="error">{message.error.message}</div>
              {message.error.code === 'credits_exhausted' && creditActions &&
                <button className="primary" onClick={creditActions.onGetMore}><Trans>Get more credits</Trans></button>}
              {message.error.code === 'invalid_credentials' && creditActions?.onSignIn && !readOnly &&
                <button className="primary" onClick={creditActions.onSignIn}><Trans>Sign in</Trans></button>}
              {message.error.code === 'update_required' && onGetNewVersion &&
                <button className="primary" onClick={onGetNewVersion}><Trans>Get the new version…</Trans></button>}
              {message.error.retryable && message.id === lastReplyId && !readOnly && (
                <button className="primary" onClick={() => onRetry(message.id)}><Trans>Retry</Trans></button>
              )}
            </div>
          )}
          {message.state === 'stopped' && (
            <div className="message-failure">
              <div className="meta"><Trans>Stopped before it finished.</Trans></div>
              {message.id === lastReplyId && !readOnly && (
                <button className="primary" onClick={() => onRetry(message.id)}><Trans>Retry</Trans></button>
              )}
            </div>
          )}
        </div>
      </div>
    );
  };
  // The printer panel's cards for one message's calls, 8 under its bubble.
  const activityCards = (message: Message) =>
    activitiesOf(message.id).map((activity) => {
      const own = renderActivity?.(activity);
      if (own !== undefined) return <Fragment key={activity.actionId}>{own}</Fragment>;
      return <ToolActivityCard key={activity.actionId} activity={activity} onCancel={onToolCancel} readOnly={readOnly} />;
    });

  // The proposal cards of a turn's previews, drawn in its last reply with
  // words, the way the board draws them in the Agent's bubble. A message of
  // the person's after the preview answered the card another way.
  const messageIndex = new Map(messages.map((message, index) => [message.id, index]));
  const answeredAfter = (messageId: string) =>
    messages.slice((messageIndex.get(messageId) ?? messages.length) + 1).some((message) => message.role === 'user');
  const proposalCards = (activities: ToolActivityInfo[]) =>
    activities.filter((activity) => activity.proposal).map((preview) => (
      <ProposalCard key={preview.actionId} preview={preview}
        save={toolActivities.filter((activity) => activity.approves === preview.actionId).pop()}
        closed={answeredAfter(preview.correlationId) || preview.proposal?.closed === true} disabled={replyDisabled || readOnly}
        onSave={(actionId) => onSaveProposal?.(actionId)} onSend={onSend} />
    ));

  return (
    <div className="message-thread">
      <div className="message-list" role="log" aria-label={t`AI conversation`}
        ref={scrollRef} onScroll={handleScroll}>
        <div className="message-list-content" ref={contentRef}>
          <TimelineBlocks blocks={timeline(leadingMarkers, leadingChanges, leadingWork)} onWorkCancel={onWorkCancel} readOnly={readOnly} restorePoints={readOnly ? [] : restorePoints} onRevert={readOnly ? undefined : onRevert} markerActions={markerActions} />
          {turns.map((turn) => {
            const turnMessages = messagesOf(turn);
            // A save the person approved is theirs, receipted by its note, not
            // part of the Agent's work.
            const turnActivities = turnMessages.flatMap((message) => activitiesOf(message.id)).filter((activity) => !activity.approves);
            const proposals = printerPanel ? [] : proposalCards(turnActivities);
            const proposalHost = [...turn.replies].reverse().find((reply) => reply.role === 'assistant' && reply.text);
            const working = turnMessages.some((message) => message.id === streamingMessageId);
            const last = turnMessages[turnMessages.length - 1];
            // The project chat's turn: the person's words, the line for the
            // Agent's work (whenever it worked, or is still working), its
            // replies that have words. The group is one thread item, 8 apart.
            // What follows it -- change runs, work and G-code markers -- are
            // thread items of their own.
            return (
              <Fragment key={turn.anchor.id}>
                <div className="message-group">
                  {bubble(turn.anchor)}
                  {printerPanel && activityCards(turn.anchor)}
                  {!printerPanel && turn.anchor.role !== 'assistant' && (turnActivities.length > 0 || working) && (
                    <TurnActivity activities={turnActivities} working={working} startedAt={turn.anchor.createdAt}
                      endedAt={last.createdAt} onCancel={onToolCancel} readOnly={readOnly} />
                  )}
                  {turn.replies.map((reply) => (
                    <Fragment key={reply.id}>
                      {bubble(reply, reply === proposalHost && proposals.length > 0 ? proposals : undefined)}
                      {printerPanel && activityCards(reply)}
                    </Fragment>
                  ))}
                  {!proposalHost && proposals}
                </div>
                {turnMessages.map((message) => printerBlockViews(message.id))}
                <TimelineBlocks blocks={timeline(markersAfter(turn.anchor.id), changesAfter(turn.anchor.id), workAfter(turn.anchor.id))} onWorkCancel={onWorkCancel} readOnly={readOnly} restorePoints={readOnly ? [] : restorePoints} onRevert={readOnly ? undefined : onRevert} markerActions={markerActions} />
              </Fragment>
            );
          })}
          {endNotice}
        </div>
      </div>
      {/* Chat/Jump to latest: only while the bottom is out of view. */}
      {!stick.isAtBottom && (
        <button type="button" className="jump-to-latest" aria-label={t`Jump to latest`} title={t`Jump to latest`}
          onClick={() => scrollToBottom(motion ?? {})}>
          <span className="jp-icon jp-icon-arrow-down" aria-hidden="true" />
        </button>
      )}
    </div>
  );
}
