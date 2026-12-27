#pragma once
#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Let the catalog own case selection, fixture preparation and reporting. */
static void run_catalog_case(int argc, char **argv, int first, const char *heuristic, const char *anomaly, const char *name)
{
	char *build = realpath("/proc/self/exe", NULL);
	if (!build) err(1, "locate workload generator");
	*strrchr(build, '/') = '\0';
	char **args = calloc((size_t)argc + 7, sizeof(*args));
	if (!args) err(1, "case arguments");
	size_t n = 0;
	args[n++] = "khbench";
	args[n++] = "--build";
	args[n++] = build;
	for (int i = first; i < argc; i++) args[n++] = argv[i];
	args[n++] = (char *)heuristic;
	args[n++] = (char *)anomaly;
	args[n++] = (char *)name;
	const char *const runners[] = {"../khbench"};
	for (size_t i = 0; i < sizeof(runners) / sizeof(runners[0]); i++) {
		char *runner;
		if (asprintf(&runner, "%s/%s", build, runners[i]) < 0) err(1, "locate khbench");
		execv(runner, args);
		if (errno != ENOENT && errno != ENOTDIR) err(1, "start %s", runner);
		free(runner);
	}
	execvp("khbench", args);
	err(1, "start khbench (build the suite or put khbench on PATH)");
}
