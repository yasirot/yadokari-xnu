/* yadokari-xnu: Darwin の ioctl の番号 (bsd/sys/ioccom.h、ttycom.h、filio.h) */
#define _IOC_VOID  0x20000000U
#define _IOC_OUT   0x40000000U
#define _IOC_IN    0x80000000U
#define _IOC(inout, group, num, len) ((inout) | (((len) & 0x1fffU) << 16) | ((group) << 8) | (num))
#define _IO(g, n)       _IOC(_IOC_VOID, (g), (n), 0)
#define _IOR(g, n, t)   _IOC(_IOC_OUT, (g), (n), sizeof(t))
#define _IOW(g, n, t)   _IOC(_IOC_IN, (g), (n), sizeof(t))
#define _IOWR(g, n, t)  _IOC(_IOC_IN | _IOC_OUT, (g), (n), sizeof(t))

#define TIOCEXCL     0x2000740dU
#define TIOCNXCL     0x2000740eU
#define TIOCFLUSH    0x80047410U
#define TIOCGETA     0x40487413U
#define TIOCSETA     0x80487414U
#define TIOCSETAW    0x80487415U
#define TIOCSETAF    0x80487416U
#define TIOCGETD     0x4004741aU
#define TIOCSETD     0x8004741bU
#define TIOCSBRK     0x2000747bU
#define TIOCCBRK     0x2000747aU
#define TIOCGPGRP    0x40047477U
#define TIOCSPGRP    0x80047476U
#define TIOCOUTQ     0x40047473U
#define TIOCSTI      0x80017472U
#define TIOCNOTTY    0x20007471U
#define TIOCSTOP     0x2000746fU
#define TIOCSTART    0x2000746eU
#define TIOCMSET     0x8004746dU
#define TIOCMBIS     0x8004746cU
#define TIOCMBIC     0x8004746bU
#define TIOCMGET     0x4004746aU
#define TIOCGWINSZ   0x40087468U
#define TIOCSWINSZ   0x80087467U
#define TIOCSCTTY    0x20007461U
#define TIOCDRAIN    0x2000745eU
#define TIOCCONS     0x80047462U
#define TIOCGSID     0x40047463U

#define FIOCLEX      0x20006601U
#define FIONCLEX     0x20006602U
#define FIONREAD     0x4004667fU
#define FIONBIO      0x8004667eU
#define FIOASYNC     0x8004667dU
#define FIOSETOWN    0x8004667cU
#define FIOGETOWN    0x4004667bU

/* Linux の名前 (musl と busybox が使う)。tcgetattr などは src/termios/x86_64_xnu で TIOCGETA などに直す */
#define TCGETS       TIOCGETA
#define TCSETS       TIOCSETA
#define TCSETSW      TIOCSETAW
#define TCSETSF      TIOCSETAF
#define TIOCINQ      FIONREAD
#define TIOCSER_TEMT 0x01

#define TIOCM_LE   0x001
#define TIOCM_DTR  0x002
#define TIOCM_RTS  0x004
#define TIOCM_ST   0x008
#define TIOCM_SR   0x010
#define TIOCM_CTS  0x020
#define TIOCM_CAR  0x040
#define TIOCM_RNG  0x080
#define TIOCM_DSR  0x100
#define TIOCM_CD   TIOCM_CAR
#define TIOCM_RI   TIOCM_RNG

#define N_TTY 0
