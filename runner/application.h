#pragma once
#include "hb.h"

void application_resolve(Case *c, Json *host);
void application_run(Case *c, const char *observer_binary, const char *observer_object);
bool application_cleanup(Case *c);
