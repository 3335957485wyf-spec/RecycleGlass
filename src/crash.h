/* Unhandled-exception reporter: writes the faulting address and a symbolised
 * stack to the app log so a crash can be diagnosed from the file. */
#ifndef RG_CRASH_H
#define RG_CRASH_H

void crash_install(void);

#endif
