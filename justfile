# instantWM (Blood port) helper recipes

install:
    bash ./scripts/install.sh

install-debug:
    bash ./scripts/install.sh debug

build:
    cd instantwm && blood build --release
    cd ctl && blood build --release

check:
    cd instantwm && blood check
    cd ctl && blood check

lint:
    cd instantwm && blood lint
    cd ctl && blood lint

test:
    cd instantwm && blood test --engine vm

test-native:
    cd instantwm && BLOOD_JOBS=1 xvfb-run -a -s "-screen 0 1280x800x24" blood test --release --engine native
