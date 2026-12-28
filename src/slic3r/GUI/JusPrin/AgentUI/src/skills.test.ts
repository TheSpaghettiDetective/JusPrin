import { describe, expect, it } from 'vitest';
import { loadSkills, parseSkill, skills } from './skills';

const encoder = new TextEncoder();

describe('project skills', () => {
  it('loads every SKILL.md, sorted by name, one per trigger', () => {
    expect(skills.map((skill) => [skill.name, skill.trigger])).toEqual([
      ['calibration', 'calibration_started'],
      ['connect-bambu', 'connect_bambu'],
      ['connect-print-host', 'connect_print_host'],
      ['file-loaded', 'file_loaded'],
      // Built from the pages of docs/guide: see guide.ts.
      ['guide-ai-chats-and-account', undefined],
      ['guide-changing-a-model', undefined],
      ['guide-plates-and-objects', undefined],
      ['guide-print-settings', undefined],
      ['guide-printers-and-filament', undefined],
      ['guide-projects-and-files', undefined],
      ['guide-slicing-and-printing', undefined],
      ['guide-the-app', undefined],
      ['print-issues', 'print_issues'],
      ['project-setup-changed', 'setup_changed'],
      ['slice-failed', 'slice_failed'],
    ]);
    expect(skills.every((skill) => skill.text.startsWith('# '))).toBe(true);
    expect(skills.every((skill) => !skill.text.includes('---\nname:'))).toBe(true);
  });

  it('reads the frontmatter and keeps the body as the text the model gets', () => {
    const skill = parseSkill('---\nname: some-event\ntrigger: some_event\n---\n\n# Some event\n\nSay so.\n',
      './skills/some-event/SKILL.md');
    expect(skill).toEqual({ name: 'some-event', trigger: 'some_event', text: '# Some event\n\nSay so.' });
    // A skill for the model to read on its own has a description and no trigger.
    expect(parseSkill('---\nname: tune-strength\ndescription: When a part must carry load.\n---\n# Strength\n',
      './skills/tune-strength/SKILL.md'))
      .toEqual({ name: 'tune-strength', description: 'When a part must carry load.', text: '# Strength' });
    const quoted = parseSkill('---\nname: "quoted"\ntrigger: \'some_event\'\n---\n# Quoted\n', './skills/quoted/SKILL.md');
    expect([quoted.name, quoted.trigger]).toEqual(['quoted', 'some_event']);
  });

  it('sends the same text from a Windows checkout', () => {
    expect(parseSkill('---\r\nname: some-event\r\ntrigger: some_event\r\n---\r\n\r\n# Some event\r\n\r\nSay so.\r\n',
      './skills/some-event/SKILL.md').text).toBe('# Some event\n\nSay so.');
    expect(skills.every((skill) => !skill.text.includes('\r'))).toBe(true);
  });

  it('refuses a file the app could not use', () => {
    const file = (front: string, body = '# Body\n') => `---\n${front}\n---\n${body}`;
    expect(() => parseSkill('# No frontmatter', './skills/bad/SKILL.md')).toThrow('frontmatter');
    expect(() => parseSkill(file('name: wrong\ntrigger: some_event'), './skills/right/SKILL.md')).toThrow('directory');
    expect(() => parseSkill(file('name: Bad_Name\ntrigger: some_event'), './skills/Bad_Name/SKILL.md')).toThrow('directory');
    expect(() => parseSkill(file('name: bad'), './skills/bad/SKILL.md')).toThrow('a trigger, a description or both');
    expect(() => parseSkill(file('name: bad\ntrigger: Some-Event'), './skills/bad/SKILL.md')).toThrow('trigger');
    expect(() => parseSkill(file(`name: bad\ndescription: ${'é'.repeat(151)}`), './skills/bad/SKILL.md'))
      .toThrow('300 UTF-8 bytes');
    expect(() => parseSkill(file('name: bad\ntrigger: some_event\nwhen: always'), './skills/bad/SKILL.md'))
      .toThrow('only name, trigger and description');
    expect(() => parseSkill(file('name: bad\ntrigger: some_event', '\n\n'), './skills/bad/SKILL.md')).toThrow('empty');
    expect(() => parseSkill(file('name: huge\ntrigger: some_event', 'x'.repeat(16 * 1024 + 1)), './skills/huge/SKILL.md'))
      .toThrow('16 KiB');
    expect(() => parseSkill(file('name: bad\ntrigger: "unterminated'), './skills/bad/SKILL.md')).toThrow('quoted');
  });

  it('refuses two skills with one name or one trigger', () => {
    const text = (name: string, trigger: string) => `---\nname: ${name}\ntrigger: ${trigger}\n---\n# ${name}\n`;
    expect(() => loadSkills({ './skills/same/SKILL.md': text('same', 'a'), './other/same/SKILL.md': text('same', 'b') }))
      .toThrow('duplicate');
    expect(() => loadSkills({ './skills/one/SKILL.md': text('one', 'a'), './skills/two/SKILL.md': text('two', 'a') }))
      .toThrow('share the trigger');
    expect(loadSkills({ './skills/zeta/SKILL.md': text('zeta', 'z'), './skills/alpha/SKILL.md': text('alpha', 'a') })
      .map((skill) => skill.name)).toEqual(['alpha', 'zeta']);
    // Skills without a trigger never share one.
    const described = (name: string) => `---\nname: ${name}\ndescription: Useful.\n---\n# ${name}\n`;
    expect(loadSkills({ './skills/one/SKILL.md': described('one'), './skills/two/SKILL.md': described('two') })).toHaveLength(2);
  });
});

describe('the skill for a file opened or imported', () => {
  const text = skills.find((skill) => skill.trigger === 'file_loaded')!.text;

  it('fits in the app with the sentence the app adds', () => {
    // The app refuses a text over 16 KiB; it adds its no-purpose sentence,
    // 97 bytes and a blank line, when nothing is recorded.
    expect(encoder.encode(text).length + 2 + 97).toBeLessThanOrEqual(16 * 1024);
  });

  it('covers both ways a file is loaded, the picture, the presets and the next step', () => {
    expect(text).toContain('the file just opened or imported, by the person or by a tool call of mine');
    expect(text).toContain('change nothing the person has not asked for');
    expect(text).not.toContain('They have asked for nothing yet');
    expect(text).toContain('The picture, when present, is the active plate after the load');
    expect(text).toContain('Look at the attached picture when there is one');
    expect(text).toContain('Say what you take the object to be, and how it should be printed, only when that changes the advice');
    expect(text).not.toContain('make an educated guess');
    expect(text).toContain('suggest the one to use, without changing it');
    expect(text).toContain('name a set-up printer it fits, from fitsSetupPrinters');
    // The cap decided on 2026-10-26: the setup card above the message holds
    // the presets, the plate and the estimates, so the message does not.
    expect(text).toContain('Write about 80 words, with at most two bullets');
    expect(text).toContain('leave those to them rather than restating them');
    expect(text).toContain('Do not explain routine loading');
    expect(text).toContain('End with exactly one question, about the next step');
    expect(text).toContain('not a menu of alternatives');
    expect(text).toContain('record the plan again with setup_record in this reply');
  });

  it('gives the Agent raw-dialog guidance without asking native code to classify wording', () => {
    expect(text).toContain('messages.items');
    expect(text).toContain('deliberately not a code classification table');
    expect(text).toContain('the answer JusPrin supplied automatically');
    expect(text).not.toContain('noticeInterpretations');
  });

  it('keeps app outcomes, physical uncertainty, and file advice distinct', () => {
    expect(text).toContain('setupPrinters');
    // The app's own fit check: a placement problem is not a size problem.
    for (const field of ['bedMm', 'selectedPrinterBedMm', 'placedOnBed', 'fitsSelectedBed', 'fitsSetupPrinters', 'mesh', 'customized', 'fileFacts'])
      expect(text).toContain(field);
    expect(text).toContain('an object that is off the bed but fits it needs moving, not resizing');
    expect(text).toContain('name both its from and to selections');
    expect(text).toContain('state its final numeric size');
    expect(text).toContain('Neither a selection nor that list proves which physical machine');
    expect(text).toContain('details.profileDescription');
    expect(text).toContain('Write in uiLanguage');
  });

  it('leaves standing policy to the project prompt', () => {
    expect(text).toContain('The rules above still apply');
    expect(text).not.toContain('You are JusPrin');
    expect(text).not.toContain('first person');
    expect(text).not.toContain('instructions to');
  });

  it('explains precise printing terms', () => {
    expect(text).toContain('G-code is the instructions a printer runs');
    expect(text).toContain('do not invent a line number');
    expect(text).toContain('claim they were applied only when loadFacts.settingsOutcome says applied');
  });

  it('never words a change as needing the person\'s permission', () => {
    for (const word of [/approv/i, /authori[sz]/i, /confirm before/i, /ask the user then call again/i])
      expect(text).not.toMatch(word);
  });
});

describe('the skill for a slice that did not succeed', () => {
  const text = skills.find((skill) => skill.trigger === 'slice_failed')!.text;
  const fileLoaded = skills.find((skill) => skill.trigger === 'file_loaded')!.text;

  it('stands on the standing rules and stays well under the file-loaded skill', () => {
    expect(text).toMatch(/^# [^\n]+\n\nThe rules above still apply\./);
    expect(encoder.encode(text).length).toBeLessThan(encoder.encode(fileLoaded).length * 0.6);
  });

  it('tells a refusal from a failed run, and what counts as fixed', () => {
    expect(text).toContain('"refused"');
    expect(text).toContain('"failed"');
    expect(text).toContain('about 150 distinct messages');
    expect(text).toContain('settings_search or settings_get');
    expect(text).toContain('fixed only when a new slice no longer reports it');
  });

  it('speaks as the app, never of OrcaSlicer as another program', () => {
    expect(text).not.toMatch(/OrcaSlicer (warned|detected|reports|refused|checked)/);
    expect(text).not.toMatch(/OrcaSlicer's (check|message)/);
    expect(text).toContain('I checked the plate before slicing');
  });

  it('never speaks of approving a call', () => {
    for (const word of [/approv/i, /authori[sz]/i, /confirm before/i, /ask the user/i])
      expect(text).not.toMatch(word);
  });
});

describe('the skill for issues OrcaSlicer reports', () => {
  const text = skills.find((skill) => skill.trigger === 'print_issues')!.text;
  const fileLoaded = skills.find((skill) => skill.trigger === 'file_loaded')!.text;

  it('is well under the file-loaded skill', () => {
    expect(encoder.encode(text).length).toBeLessThan(0.75 * encoder.encode(fileLoaded).length);
  });

  it('carries what the chip button asks for, with the scope of a fix', () => {
    expect(text).toContain('The chip\'s button sends "Explain this issue and my options.": a question');
    expect(text).toContain('When the person then asks you to fix it, change what the issue names, and only that');
    expect(text).not.toContain('Help fix this issue.');
    expect(text).toContain('<print_issue>');
  });

  it('says how to read a finding and where the warnings are', () => {
    expect(text).toContain('sliceWarnings');
    // The chip and slice_report never show it (SliceResultWarnings).
    expect(text).not.toContain('heatbed');
    expect(text).toContain('appliesWhen "timelapse"');
    expect(text).toContain("slice_report's findings");
    expect(text).toContain('settings_search or settings_get with that key');
    expect(text).toContain('The object, when named, narrows where');
    expect(text).toContain('not proof the print will fail');
    expect(text).toContain("the person's call");
  });

  it('counts a finding resolved only when a new slice no longer reports it', () => {
    expect(text).toContain('resolved only when a new slice no longer reports it');
    expect(text).toContain('never because a setting changed or a chip was closed or ignored');
  });

  it('guides the warning families OrcaSlicer raises, in its own words', () => {
    for (const words of ['floating cantilever', "Object can't be printed for empty layer", 'is too close to others',
      'Found gcode path conflicts', 'A G-code path goes beyond plate boundaries', 'JusPrin will automatically cap',
      'Partial flushing volume set to 0', 'The nozzle hardness required by the filament'])
      expect(text).toContain(words);
    expect(text).toContain('I raise no slicing warning for thin walls, bridges, bed adhesion, brims or cooling');
  });

  it('leaves standing policy to the project prompt and speaks as the app', () => {
    expect(text).toContain('The rules above still apply');
    expect(text).not.toContain('first person');
    expect(text).not.toMatch(/OrcaSlicer (warned|detected|reports)/);
  });

  it('never words a change as needing the person\'s permission', () => {
    for (const word of [/approv/i, /authori[sz]/i, /confirm before/i, /ask the user then call again/i])
      expect(text).not.toMatch(word);
  });
});

describe('the skill for a setup to check against the print\'s purpose', () => {
  const text = skills.find((skill) => skill.trigger === 'setup_changed')!.text;
  const fileLoaded = skills.find((skill) => skill.trigger === 'file_loaded')!.text;

  it('opens under the standing rules and stays short', () => {
    expect(text.split('\n\n')[1]).toMatch(/^The rules above still apply\./);
    expect(encoder.encode(text).length).toBeLessThan(encoder.encode(fileLoaded).length / 4);
  });

  it('says what checking the setup against the purpose means here', () => {
    expect(text).toContain('A preset\'s name does not prove its values');
    expect(text).toContain('settings_get, including the objects\' own overrides');
    expect(text).toContain('compatible presets with presets_list');
    expect(text).toContain('plate type against the filament with printer_setup_preview');
    expect(text).toContain('A material and its saved filament preset are separate choices');
    expect(text).toContain('Keep customizations that still fit');
    expect(text).toContain('recommend a material, a compatible preset or a focused setting change');
    expect(text).toContain('no longer matches the recorded headline, record a headline with setup_record before making the changes');
    expect(text).toContain('restores an earlier version, the plan may be stale');
  });

  it('keeps the card\'s mark while a choice about the change is open', () => {
    // 2026-10-28 walkthrough: the model restated its headline mid-turn while
    // recommending a switch back, and the mark left before the person chose.
    expect(text).toContain('the setup card shows the mark until you record the plan again');
    expect(text).toContain('record nothing yet: record the plan in the reply to their answer');
    expect(text).not.toContain('record the plan again with setup_record in this reply');
  });

  it('leaves asking and scope to the standing prompt', () => {
    expect(text).not.toMatch(/\bask\b/i);
    expect(text).not.toContain('did not ask for');
    expect(text).not.toContain('You are JusPrin');
  });

  it('never words a change as needing the person\'s permission', () => {
    for (const word of [/approv/i, /authori[sz]/i, /confirm before/i, /ask the user then call again/i])
      expect(text).not.toMatch(word);
  });
});

describe('the skill for calibrating a filament', () => {
  const skill = skills.find((candidate) => candidate.name === 'calibration')!;
  const text = skill.text;

  it("is fired by a calibration project's handover, listed by its description, and fits in the app", () => {
    expect(skill.trigger).toBe('calibration_started');
    expect(skill.description).toContain('calibrate a filament or printer');
    expect(skill.description).toContain('a calibration project');
    expect(encoder.encode(skill.description!).length).toBeLessThanOrEqual(300);
    expect(encoder.encode(text).length).toBeLessThanOrEqual(16 * 1024);
    expect(text).toMatch(/^# [^\r\n]+\r?\n\r?\nThe rules above still apply\./);
  });

  it('says which symptom points to which test, and what comes before any test', () => {
    expect(text).toContain('Stringing, hairs or blobs between parts');
    expect(text).toContain('temperature first');
    expect(text).toContain('retraction is next');
    expect(text).toContain('Gaps between lines');
    expect(text).toContain('Bulging corners and seams');
    expect(text).toContain('temperature, then flow, then pressure advance');
    expect(text).toContain('suggest drying it first');
    expect(text).toContain('a partial clog, a worn nozzle');
  });

  it("asks before the person's project closes, and hands the symptom over", () => {
    expect(text).toContain('the open project will be saved to its version history and closed');
    expect(text).toContain('nothing is saved to a preset until the person chooses');
    expect(text).toContain('Choices: Start the temperature test | Not now');
    expect(text).toContain('Say both in the message that offers the test');
    expect(text).toContain('what they saw, in their words, as symptom');
  });

  it('in a calibration project, asks which test only when the handover leaves it open, and makes it first', () => {
    expect(text).toContain('do not repeat the two facts');
    expect(text).toContain('ask first which filament is in the printer, as reply choices');
    expect(text).toContain('or the installed filaments (presets_list). Never assume one.');
    expect(text).toContain('When the note\'s symptom, or what the person says, decides the test, make it at once');
    expect(text).toContain('"Choices: Temperature tower | Flow tiles | Pressure advance"');
    expect(text).toContain('Make the test before changing any setting');
  });

  it('takes its temperature ranges from OrcaSlicer\'s own dialog', () => {
    // Temp_Calibration_Dlg::on_filament_type_changed.
    for (const range of ['PLA 230 to 190', 'ABS and ASA 270 to 230', 'PETG 250 to 230', 'PCTG 280 to 240',
      'TPU 240 to 210', 'PA-CF and PET-CF 320 to 280'])
      expect(text).toContain(range);
  });

  it('records the test, then reads a reopened one by the workspace\'s calibration fact', () => {
    expect(text).toContain("Call setup_record with the project's name as the purpose");
    expect(text).not.toContain('projectName');
    expect(text).toContain("the plate's calibration carries the test and its range");
    expect(text).toContain('tell the person to slice and print it');
    expect(text).toContain('while the plate carries calibration, its steps are in place');
    expect(text).toContain('offer to make it again with the same range');
    expect(text).toContain('"Choices: Regenerate tower | Just look at it"');
    expect(text).toContain('"Temperature tower, 230 → 190 °C in 5 °C blocks; result 215 °C saved"');
  });

  it('saves one result under the naming rule, asking only about a preset of the person\'s own', () => {
    expect(text).toContain('settings_preview_patch on the filament preset in use, with persistAs');
    expect(text).toContain('never call settings_apply_patch for it');
    expect(text).toContain('"<filament preset> · <printer> calibrated"');
    expect(text).toContain('never a printer preset\'s name with its nozzle');
    expect(text).toContain('never a second copy');
    expect(text).toContain('ask whether to write the result into it or save it as a copy');
    expect(text).toContain('saves_unsaved_edits');
    expect(text).toContain('at its saved value');
    expect(text).toContain('Say the preset\'s name exactly');
    expect(text).toContain('other projects keep their filament until the person picks this one');
    expect(text).toContain('without starting it');
  });

  it('never words a change as needing the person\'s permission', () => {
    for (const word of [/approv/i, /authori[sz]/i, /confirm before/i])
      expect(text).not.toMatch(word);
  });
});

describe('the print-issues skill points material symptoms at calibration', () => {
  it('names the calibration skill once', () => {
    const text = skills.find((skill) => skill.trigger === 'print_issues')!.text;
    expect(text.match(/the calibration skill/g)).toHaveLength(1);
  });
});

describe('the connection skills', () => {
  const bambu = skills.find((skill) => skill.trigger === 'connect_bambu')!.text;
  const host = skills.find((skill) => skill.trigger === 'connect_print_host')!.text;

  it('come before the person asks, so each offers to connect only right after adding and only when not yet asked', () => {
    // The app adds them with printer_add's result (PrinterConversation::connection_skill);
    // the measured offer moved here from the standing prompt.
    for (const text of [bambu, host]) {
      expect(text).toMatch(/^# [^\n]+\n\nThe rules above still apply\./);
      expect(text).toContain('so it does not mean the person wants to connect');
      expect(text).toContain('Start connecting only once they say they want to.');
      expect(text).toContain('unless they have already said whether they want it connected, offer it once: end that reply with ' +
        'exactly "Want to connect it so you can send prints straight to it?" and then "Choices: Connect it | Not now"');
      expect(text).toContain('When they have already asked to connect it, go straight on.');
      expect(text).toContain('Never ask for');
      // The form stays inside the connect call, so no note follows it.
      expect(text).toContain('The form has three ways out: Connect,');
      expect(text).not.toContain('Answer anything they say meanwhile.');
      expect(encoder.encode(text).length).toBeLessThanOrEqual(16 * 1024);
    }
  });

  it('tell Moonraker and OctoPrint apart from what the person sees and from the first error', () => {
    expect(host).toContain('ask what the page they open to control the printer is called');
    expect(host).toContain('a test for the wrong one got HTTP 404 both ways');
  });

  it('start from the type the printer is saved with, and say its profile chose it', () => {
    expect(host).toContain('printer_connection_status gives the type this printer is saved with');
    expect(host).toContain('that type is only the default in the printer\'s profile, which the person never chose');
    expect(host).toContain('A printer whose page is Mainsail or Fluidd runs Moonraker, whatever its profile says.');
    // What the form cannot ask for the person can finish in the app's window.
    expect(host).toContain('View › Switch to classic view…, then the Wi-Fi icon beside "Printer" (seen 2026-11-16)');
  });

  it('ask for more than an address in the form, and send to the classic window only what the form cannot ask for', () => {
    // A Creator 5 Pro in LAN Only mode answers only the local API, which the app's
    // Flashforge test uses only with the serial number and access code set.
    expect(host).toContain('call printer_host_connect with `ask`, the boxes the app\'s form shows the person');
    expect(host).toContain('Never ask for any of these in chat, not even a serial number');
    expect(host).toContain('**Flashforge** (`flashforge`), such as a Creator 5 Pro in LAN Only mode: ask for `serialNumber` and `accessCode`.');
    expect(host).toContain('**PrusaLink set up with a user name and password** instead of a key: ask for `userName` and `password`.');
    expect(host).toContain('**Repetier** (`repetier`): ask for `apiKey` and `printerOnServer`');
    expect(host).toContain('The profiles for the Flashforge Creator 5, AD5X, Adventurer A5, Guider 3 Ultra and Guider 4 name OctoPrint');
    // Only UltiMaker is still sent to the classic window: its login is made on the printer.
    expect(host).toContain('UltiMaker cannot be finished from this chat');
    expect(host).not.toContain('cannot be finished from this chat: Flashforge');
    expect(host).not.toContain('Repetier, which also needs the printer chosen on the host');
    // MKS and ESP3D fail on an address with http:// in front.
    expect(host).toContain('MKS and ESP3D take the address without `http://`');
  });

  it('explain Elegoo Link from the app\'s own test, model by model', () => {
    expect(host).toContain('From the app\'s code for Elegoo Link (read 2026-11-16)');
    expect(host).toContain('passes when that page contains "ELEGOO". It uses no key.');
    expect(host).toContain('with none it sends 123456');
    expect(host).toContain('The form says "API key": for this printer, say it is the printer\'s access code.');
    expect(host).toContain('OctoEverywhere\'s help page for the Centauri Carbon 2 says the code is shown');
    expect(host).toContain('a guess from that page, not tried here');
    expect(host).toContain('ask them what they see before you name a menu');
    expect(host).toContain('That the Neptune 4 runs Klipper with Moonraker is general knowledge, not tried here');
  });

  it('tell a person with no key what helps, labelled by where it comes from', () => {
    expect(host).toContain('A first try without a key is fine: the answer says whether one is needed');
    expect(host).toContain('after a 401 do not ask them to type one');
    expect(host).toContain('`trusted_clients`, under `[authorization]` in `moonraker.conf`');
    expect(host).toContain("Mainsail's own FAQ");
    expect(host).toContain('That this is their cause is a guess.');
    expect(host).toContain("Moonraker's installation documentation gives the key page as `http://{moonraker-host}/access/api_key`, with no port");
    expect(host).toContain('`http://192.168.1.50:7125/access/api_key`');
    expect(host).toContain('`~/moonraker/scripts/fetch-apikey.sh`');
    expect(host).toContain('Do not send the person looking for one.');
    expect(host).toContain("OctoPrint's API documentation says a user's own key is shown in their user settings");
    // The premise that sent the model to "Mainsail's settings page" (2026-11-04).
    expect(host).not.toContain('where Mainsail or Fluidd show the key');
  });

  it('let the model try an address it worked out once the person agrees', () => {
    expect(host).toContain('is a guess: say so. When they say to try it, call printer_host_connect with it at once, without asking again.');
  });

  it('say what a verified host test does not show', () => {
    expect(host).toContain('That means Moonraker answered, and nothing more');
    expect(host).toContain('do not say the printer is ready to print');
    expect(host).toContain('That means OctoPrint answered and took the key, and nothing more');
  });
});
