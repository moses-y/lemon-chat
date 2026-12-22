// this file declares stunnel startup and certificate renewal

#ifndef STUNNEL_H
#define STUNNEL_H

#include "../definitions.h"

void stunnel__launch(void);
void stunnel__renew_certificate_if_due(void);
void stunnel__check_https_listener(void);
boole stunnel__https_is_ready(void);
boole stunnel__was_started(void);

#endif
