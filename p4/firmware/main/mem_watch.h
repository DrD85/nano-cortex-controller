#pragma once

// Internal RAM watch (mem_watch.c): a "memory low" log line whenever the lowest free internal RAM drops by 1 KB.
void mem_watch_start(void);
// One line now (plus stacks / per-task memory in measuring builds).
void mem_watch_report(void);
