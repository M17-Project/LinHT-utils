# CoreMark for the Cortex-M33

`linht-coremark-m33.fw` is an ELF file that Linux loads into the M33 of the
i.MX93. EXTRA > TESTS > CPU M33 of linht-menu runs it. By hand, as root:

```
cd /sys/class/remoteproc/remoteproc0
echo linht-coremark-m33.fw > firmware   # from /lib/firmware
echo start > state
cat /sys/kernel/debug/remoteproc/remoteproc0/trace0   # after about 20 s, or 25 s at 67 MHz
echo stop > state
```

The built file is in the repository, because the image is built without a
compiler for the M33. After a change run `make` here on a PC with
`arm-none-eabi-gcc` (the file was built with 14.2) and commit it too.

- Bare metal: code in the code TCM, data and stack in the data TCM, no
  interrupts, no NXP SDK. `../coremark` (submodule) is used unchanged.
- The time comes from the 24 MHz system counter, so the result does not depend
  on the clock of the M33, which belongs to Linux and is only measured.
- Built with `-O2`, as the CoreMark of the A55 cores: 2.79 CoreMark per MHz, 698
  at 250 MHz and 186 at 67 MHz (2026-12-19, validated runs).
- The size of the resource table has to be a multiple of 16, or the kernel stops
  with an oops in the start, and remoteproc is stuck until a reboot.
