// The page and the native host agree through resources/jusprin/home/protocol.json.
// These cases fail if the typed view drifts from the shared file.

import { describe, expect, it } from 'vitest';
import protocolJson from '@resources/jusprin/home/protocol.json';
import { isEnvelope, PAGE_CAPABILITIES, PROTOCOL_NAME, PROTOCOL_VERSION } from './protocol';
import type { HostMessageType, PageMessageType } from './protocol';

describe('protocol constants come from the shared file', () => {
  it('names this protocol and its version', () => {
    expect(PROTOCOL_NAME).toBe('jusprin-home-bridge');
    expect(PROTOCOL_VERSION).toBe(protocolJson.version);
    expect(PAGE_CAPABILITIES).toEqual(protocolJson.capabilities);
  });

  // A type the page can name but the file does not list would be sent and
  // never answered.
  it('declares exactly the message types the file lists', () => {
    const page: PageMessageType[] = [
      'hello',
      'state_request',
      'open_project',
      'rename_project',
      'duplicate_project',
      'export_project',
      'delete_project',
      'new_project',
      'open_file',
      'open_dropped_files',
      'launch_monitor',
      'add_printer',
      'connect_printer',
      'calibrate_printer',
      'open_printer_settings',
      'rename_printer',
      'remove_printer',
      'confirm_answer',
      'open_preferences',
      'history_request',
      'history_back',
      'open_in_chat',
      'export_gcode',
      'print_again',
      'print_report_choose_photo',
      'print_report_send',
      'onboarding_sign_in',
      'onboarding_sign_in_cancel',
      'onboarding_sign_in_email',
      'onboarding_sign_in_code',
      'onboarding_sign_in_password',
      'onboarding_sign_in_send_code',
      'onboarding_sign_in_reopen',
      'onboarding_open_link',
      'onboarding_open_preferences',
      'onboarding_leave_welcome',
      'onboarding_back',
      'onboarding_way',
      'onboarding_import',
      'onboarding_import_continue',
      'onboarding_assume_default',
      'onboarding_printer_form',
      'agent_card_dismiss',
      'agent_setup_dismiss',
      'report_error',
    ];
    const host: HostMessageType[] = [
      'hello_ack',
      'hello_reject',
      'state',
      'projects',
      'printers',
      'appearance',
      'printer_error',
      'onboarding_error',
      'bridge_error',
      'confirm',
      'screen',
      'history',
      'print_report_photo',
      'print_report_result',
    ];
    expect([...page].sort()).toEqual([...protocolJson.pageMessageTypes].sort());
    expect([...host].sort()).toEqual([...protocolJson.hostMessageTypes].sort());
  });
});

describe('isEnvelope', () => {
  it('accepts a well-formed envelope of this protocol', () => {
    expect(isEnvelope({ protocol: PROTOCOL_NAME, version: PROTOCOL_VERSION, id: 'h-1', type: 'state', payload: {} })).toBe(true);
  });

  it('rejects anything else', () => {
    expect(isEnvelope(null)).toBe(false);
    expect(isEnvelope('text')).toBe(false);
    // The Agent page's traffic must not be read as Home's.
    expect(isEnvelope({ protocol: 'jusprin-agent-bridge', version: 1, id: 'x', type: 'state' })).toBe(false);
    expect(isEnvelope({ protocol: PROTOCOL_NAME, id: 'x', type: 'state' })).toBe(false);
  });
});
