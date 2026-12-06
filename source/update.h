#pragma once
#include <3ds.h>

typedef enum { UP_IDLE, UP_CHECKING, UP_NONE, UP_AVAILABLE, UP_INSTALLING, UP_DONE, UP_FAIL } UpState;

void update_check(void);    // looks for a newer release in the background
void update_install(void);  // downloads and installs it (after UP_AVAILABLE)
void update_exit(void);
void update_relaunch_on_exit(void); // restart into the new version when the app closes

UpState update_state(void);
const char *update_message(void);
const char *update_current(void);
const char *update_latest(void);
float update_progress(void); // 0..1 while installing
