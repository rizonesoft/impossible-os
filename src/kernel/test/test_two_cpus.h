/* Run one side of a test on another CPU (test_registry_smp.c). */
#ifndef TEST_TWO_CPUS_H
#define TEST_TWO_CPUS_H

/* Run `side` on another CPU, in a deferred call. 0, with a skip, when there is none. */
int test_other_cpu_start(void (*side)(void));
/* For the other side: whether this one is still at work. */
int test_other_cpu_wanted(void);
/* End it and wait for it. 0: it never came back, and what it uses may not be freed. */
int test_other_cpu_finish(void);

#endif
