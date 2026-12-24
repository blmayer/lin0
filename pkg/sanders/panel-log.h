/* One line in /var/log/panel.log. The panel tails this file, so the
 * order is the order the lines were written. */
#ifndef PANEL_LOG_H
#define PANEL_LOG_H
#include <stdio.h>
static void panel_log(const char *name, const char *msg)
{
	FILE *f = fopen("/var/log/panel.log", "a");

	if (!f)
		return;
	fprintf(f, "[%s] %s\n", name, msg);
	fclose(f);
}
#endif
