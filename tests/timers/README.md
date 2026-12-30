# Timer tests

Run `tests/timers/run.sh` with Bash, Python 3 and C and C++17 compilers. The script builds a temporary copy
of the core and removes it on exit. Set `JOBS` to change the default of four concurrent compiler processes.

The test creates a minimal DS header and uses the HLE BIOS. With both CPUs halted, it drives the timer
registers and event scheduler for ARM9 and ARM7. It checks chained overflows, interrupts, stopping and
restarting a timer pair, and transitions between count-up and prescaled modes.
