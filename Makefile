# ninpia — Clean-room macOS Tahoe AMD Phoenix (Radeon 780M) Full-Stack Driver Suite
# SPDX-License-Identifier: MIT

.PHONY: all deps build build-userspace test test-stress fuzz fuzz-regress audit contracts diag diag-json preflight clean

all: build test

deps:
	@bash scripts/setup_deps.sh --all

build:
	@bash scripts/build_all.sh

build-userspace:
	@sh tools/build.sh && sh daemons/build.sh && sh apps/NinpiaBar/build.sh

test:
	@bash scripts/test_all.sh

test-stress:
	@bash scripts/test_stress.sh

fuzz:
	@bash scripts/run_fuzz.sh

fuzz-regress:
	@bash scripts/run_fuzz.sh --regress

contracts:
	@python3 scripts/audit_contracts.py --live

diag:
	@bash scripts/ninpia_diag.sh

diag-json:
	@bash scripts/ninpia_diag.sh --json

audit:
	@python3 scripts/audit_cleanroom.py && python3 scripts/audit_contracts.py

preflight:
	@bash scripts/install_ninpia.sh --preflight

clean:
	@rm -rf build kexts/NinpiaDisplay/abi/*.hpp
