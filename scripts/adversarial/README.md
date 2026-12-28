# Adversarial X11 client harness

Reusable client source: [`testclients/adv_x11.c`](../../testclients/adv_x11.c).

Native regression tests live in
[`instantwm/backend/x11/adversarial_x11_tests.blood`](../../instantwm/backend/x11/adversarial_x11_tests.blood);
they compile the client into a temporary directory and run it against the
real X11 backend under Xvfb (10 native tests + 1 VM layout test). Results and
findings are in [`docs/audits/ADVERSARIAL-X11.md`](../../docs/audits/ADVERSARIAL-X11.md).

## Build and run manually

```sh
gcc -std=c11 -O2 testclients/adv_x11.c -o /tmp/adv_x11 -lX11 -lXext

# Inside a running instantWM X11 session:
./adv_x11 window --state fullscreen --class Demo --report /tmp/demo.report
./adv_x11 dialog --modal --report /tmp/dialog.report
./adv_x11 mapstorm 30 --report /tmp/storm.report
./adv_x11 grab confine --report /tmp/grab.report
./adv_x11 multi 4 --drop-first-after 200 --report /tmp/multi.report
./adv_x11 badmessages --report /tmp/badmsg.report
```

Every mode appends unbuffered report lines (`WIN <id> <role>`, `READY`,
`MAP`, `CONFIGURE`, `FOCUS_IN`, `WM_PROTOCOL ...`, `GRAB 0`, `DONE`,
`SKIP argb`, ...). Useful flags:

- `--override`, `--input-only`, `--shape`, `--argb`, `--borderless`
- `--raw-hints "flags,x,y,w,h,minw,minh,maxw,maxh,incw,inch,minax,minay,maxax,maxay,basew,baseh,gravity"`
  with `--hints-format 8|16|32` / `--hints-count N`
- `--state fullscreen,max_vert,max_horz,above,below` (pre-map `_NET_WM_STATE`)
- `--transient <win>`, `--modal`, `--dialog-type`
- `--urgent`, `--never-focus`, `--steal-focus`, `--take-focus`, `--no-delete`,
  `--no-protocols`
- `--lifetime MS`, `--self-resize W --self-resize-h H --resize-count N`
- `--report PATH` (required for test synchronization)

## Run the native adversarial tests

From `instantwm/` with a scratch `TMPDIR` when `/tmp` is small:

```sh
export TMPDIR=/home/benjamin/stuff/.tmp
printf '%s' "$PWD/.." > /home/benjamin/stuff/instantWM-blood/.blood/k2-cache/checkout-root.main
xvfb-run -a -s "-screen 0 1280x800x24" \
  BLOOD_CC=clang-19 blood test --release --engine native \
  --db /home/benjamin/stuff/instantWM-blood/.blood -k "adversarial x11"
```

The pure layout-overflow test runs on the VM engine:

```sh
BLOOD_CC=clang-19 blood test --engine vm \
  --db /home/benjamin/stuff/instantWM-blood/.blood \
  -k "adversarial absurd size hints"
```
