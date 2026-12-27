# instantWM (Blood port) helper recipes

install:
    bash ./scripts/install.sh

install-debug:
    bash ./scripts/install.sh debug

build:
    cd instantwm && blood build --release
    cd ctl && blood build --release

check:
    scripts/check_test_boundaries.py
    python3 scripts/test_boundaries_test.py
    cd instantwm && blood check
    cd ctl && blood check

lint:
    cd instantwm && blood lint
    cd ctl && blood lint

test:
    scripts/test.sh vm

test-native:
    scripts/test.sh native

test-integration:
    scripts/test.sh integration
