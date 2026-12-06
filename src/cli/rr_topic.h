/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CLI_TOPIC_H
#define RR_CLI_TOPIC_H

/* argv[0] is the name of the subcommand. Each returns a CLI_EXIT_* code. */
int topic_create(int argc, char **argv);
int topic_list(int argc, char **argv);
int topic_show(int argc, char **argv);
int topic_drop(int argc, char **argv);
int topic_sample(int argc, char **argv);
int topic_alter(int argc, char **argv);
int topic_enable_ext(int argc, char **argv);
int topic_disable_ext(int argc, char **argv);

#endif
