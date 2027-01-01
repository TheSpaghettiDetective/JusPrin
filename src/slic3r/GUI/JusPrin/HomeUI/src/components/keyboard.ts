// Keys inside the page's menus and dialogs.

import type { KeyboardEvent } from 'react';

// Arrow keys, Home and End move between a menu's rows; greyed rows are passed
// over.
export function moveInMenu(event: KeyboardEvent, menu: HTMLElement): void {
  if (!['ArrowDown', 'ArrowUp', 'Home', 'End'].includes(event.key)) return;
  event.preventDefault();
  const items = Array.from(menu.querySelectorAll<HTMLButtonElement>('[role="menuitem"]:not(:disabled)'));
  const index = items.indexOf(document.activeElement as HTMLButtonElement);
  const next =
    event.key === 'Home'
      ? 0
      : event.key === 'End'
        ? items.length - 1
        : (index + (event.key === 'ArrowUp' ? -1 : 1) + items.length) % items.length;
  items[next]?.focus();
}

// Tab goes round inside a dialog instead of leaving it, and Escape is Cancel.
export function keepInDialog(event: KeyboardEvent, dialog: HTMLElement, cancel: () => void): void {
  if (event.key === 'Escape') {
    event.stopPropagation();
    cancel();
  }
  if (event.key !== 'Tab') return;
  const controls = Array.from(dialog.querySelectorAll<HTMLElement>('input, button:not(:disabled)'));
  const first = controls[0];
  const last = controls[controls.length - 1];
  if (event.shiftKey && document.activeElement === first) {
    event.preventDefault();
    last.focus();
  }
  if (!event.shiftKey && document.activeElement === last) {
    event.preventDefault();
    first.focus();
  }
}
