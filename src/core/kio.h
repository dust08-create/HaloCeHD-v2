/* SPDX-License-Identifier: MIT
 * kio.h - x86 I/O port helpers for polled SMC reset and boot-time kernel switch. */
#ifndef H7V2_KIO_H
#define H7V2_KIO_H

static inline unsigned char  kio_in8(unsigned int p)  { unsigned char v;  __asm__ volatile("inb %w1, %0" : "=a"(v) : "Nd"((unsigned short)p)); return v; }
static inline unsigned short kio_in16(unsigned int p) { unsigned short v; __asm__ volatile("inw %w1, %0" : "=a"(v) : "Nd"((unsigned short)p)); return v; }
static inline unsigned int   kio_in32(unsigned int p) { unsigned int v;   __asm__ volatile("inl %w1, %0" : "=a"(v) : "Nd"((unsigned short)p)); return v; }
static inline void kio_out8(unsigned int p, unsigned char v)   { __asm__ volatile("outb %0, %w1" :: "a"(v), "Nd"((unsigned short)p)); }
static inline void kio_out16(unsigned int p, unsigned short v) { __asm__ volatile("outw %0, %w1" :: "a"(v), "Nd"((unsigned short)p)); }
static inline void kio_out32(unsigned int p, unsigned int v)   { __asm__ volatile("outl %0, %w1" :: "a"(v), "Nd"((unsigned short)p)); }

#endif /* H7V2_KIO_H */
