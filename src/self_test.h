#pragma once

// Headless check that the reopen capture works on this machine: starts a child
// with known arguments in a known folder, reads both back through process_info
// and reports pass/FAIL lines to the log (and to the console it was started
// from, when there is one). Returns 0 only when nothing failed. It needs no
// window, tray icon or hotkey, so CI can run it unattended.
int RunSelfTest();
