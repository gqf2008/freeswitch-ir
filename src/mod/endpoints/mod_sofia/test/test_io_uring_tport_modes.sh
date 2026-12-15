#!/bin/sh
# Run every standalone packet io_uring tport test mode.  su_port/vtable
# selection is process-global, so each mode gets a clean environment.
set -u

bin=${TEST_IO_URING_TPORT_BIN:-./test/test_io_uring_tport}
failed=0
skipped=0

run_mode() {
	name=$1
	shift
	env -u FS_SIP_IO_URING -u FS_SIP_IO_URING_PACKET -u SU_PORT "$@" "$bin"
	rc=$?
	if [ "$rc" -eq 77 ]; then
		echo "SKIP: $name (exit 77)" >&2
		skipped=1
	elif [ "$rc" -ne 0 ]; then
		echo "FAIL: $name (exit $rc)" >&2
		failed=1
	fi
}

run_mode packet env
run_mode epoll env TEST_EPOLL=1
run_mode disabled env TEST_DISABLED=1
run_mode default env TEST_DEFAULT=1
run_mode badtoken env TEST_BADTOKEN=1
run_mode su-disabled env TEST_SU_DISABLED=1

if [ "$failed" -ne 0 ]; then
	exit 1
fi
if [ "$skipped" -ne 0 ]; then
	exit 77
fi
exit 0
