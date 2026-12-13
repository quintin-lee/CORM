#!/bin/sh
# ctest wrapper for test_oracle_integration.
#
# The binary links the ODPI-C driver, which is thick-mode: even launching the
# process fails when the Oracle Instant Client (libclntsh) is absent at
# runtime. The shell pre-check skips the test cleanly unless CORM_ORACLE_DSN
# is set, so environments with the driver but no live database never exec it.
# The nightly Oracle soak job exports CORM_ORACLE_DSN and runs the real test.
if [ -n "$CORM_ORACLE_DSN" ]; then
    exec "$0" "$@"
fi
echo "SKIP: test_oracle_integration (CORM_ORACLE_DSN not set)"
exit 0
