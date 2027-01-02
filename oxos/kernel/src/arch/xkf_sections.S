// Boundary markers for conditional boot-reclaim sections (.xkf_dvd, .xkf_exf, .xkf_vdv, .xkf_fat) (#1413, #4).
// Each section starts with $a (CODE) and ends with merged const-data tail $z (.xkf_dr$z/.xkf_er$z/.xkf_vr$z/.xkf_fr$z),
// with oxosbuild pass-2 xkf_pad.S padding .xkb$z and each tail $y so [start, end) sits on exact 4 KB page boundaries.

.section .xkf_dvd$a,"xr"
.globl _xkf_dvd_start
_xkf_dvd_start:

.section .xkf_dr$z,"r"
.globl _xkf_dvd_end
_xkf_dvd_end:

.section .xkf_exf$a,"xr"
.globl _xkf_exfat_start
_xkf_exfat_start:

.section .xkf_er$z,"r"
.globl _xkf_exfat_end
_xkf_exfat_end:

.section .xkf_vdv$a,"xr"
.globl _xkf_vdvd_start
_xkf_vdvd_start:

.section .xkf_vr$z,"r"
.globl _xkf_vdvd_end
_xkf_vdvd_end:

.section .xkf_fat$a,"xr"
.globl _xkf_fatx_start
_xkf_fatx_start:

.section .xkf_fr$z,"r"
.globl _xkf_fatx_end
_xkf_fatx_end:
