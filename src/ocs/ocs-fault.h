/*
 * Test-only fault injection for the isolated OCS daemon.
 *
 * Disabled unless OCS_TEST_FAULT_POINT is set AND the process can prove it is
 * the isolated build running a generated disposable configuration against a
 * loopback database. It is never reachable from a Diameter request and it is
 * not compiled into any behaviour that the production configuration enables.
 */
#ifndef OCS_FAULT_H
#define OCS_FAULT_H

#include "ogs-core.h"

/* Returns 0 when disabled or refused; hooks are installed only when armed. */
int ocs_fault_init(void);

/* True when a failpoint is armed for this process. */
int ocs_fault_active(void);

/*
 * Explicit fault point for code paths without a registered callback hook.
 * Returns 1 only when action=fail matched and fired; crash exits, hold waits.
 */
int ocs_fault_test_point(const char *point);

#endif /* OCS_FAULT_H */
