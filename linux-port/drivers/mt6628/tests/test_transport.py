#!/usr/bin/env python3
"""Compile the actual WMT parser/send functions with a deterministic host UART.

No device access. This tests wire semantics, not kernel scheduling or hardware.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "wmt.c").read_text()


def function(name):
    start = source.rfind("static ", 0, source.index(name + "("))
    end = source.index("\n}", source.index(name + "(", start)) + 2
    return source[start:end]


parser = source[source.index("struct mt6628_stp_parser {"):source.index("struct mt6628_wmt {")]
shim = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include "bt-h4.h"
typedef uint8_t u8;
typedef uint16_t u16;
#define MT6628_RX_MAX 2048
#define MT6628_WMT_TYPE 4
#define MT6628_STP_FULL 1
#define GFP_KERNEL 0
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,y) ((x)=(y))
#define min(x,y) ((x)<(y)?(x):(y))
#define kmalloc(n,f) malloc(n)
#define kfree(p) free(p)
#define spin_lock_irqsave(l,f) ((void)(l), (f)=0)
#define spin_unlock_irqrestore(l,f) ((void)(l), (void)(f))
#define dev_warn_ratelimited(...) ((void)0)
#define mutex_lock(l) ((void)(l))
#define mutex_unlock(l) ((void)(l))
#define reinit_completion(c) (*(c)=0)
#define complete(c) (*(c)=1)
#define completion_done(c) (*(c))
#define schedule_work(w) ((*(w))++)
#define msecs_to_jiffies(x) (x)
static u16 crc16(u16 crc, const u8 *p, size_t n) {
    while (n--) { crc ^= *p++; for(int i=0;i<8;i++) crc=(crc>>1)^((crc&1)?0xa001:0); }
    return crc;
}
'''
state = r'''
struct mt6628_wmt {
    struct mt6628_stp_parser parser;
    int rx_lock, response, tx_ack, ack_work, stp_mode;
    u8 response_buf[2048], tx_seq, rx_ack;
    size_t response_len;
    bool tx_pending, tx_failed;
    bool initialized, powered, bt_enabled;
    unsigned int users;
    int lock;
    void (*bt_receive)(void *, const u8 *, size_t);
    void *bt_context;
};
static int writes, ack_after, uart_error;
static u8 last_wire[2054];
static size_t last_len;
static struct mt6628_wmt *active;
static int mt6628_uart_write(struct mt6628_wmt *w, const u8 *p, size_t n) {
    active=w; writes++; memcpy(last_wire,p,n); last_len=n;
    return uart_error;
}
static int wait_for_completion_timeout(int *c, int timeout);
static int mt6628_global_lock, control_error, poweroffs;
static struct mt6628_wmt *mt6628_global;
static int mt6628_power_on(struct mt6628_wmt *w) { w->powered=true; return 0; }
static int mt6628_chip_init(struct mt6628_wmt *w) { w->initialized=true; return 0; }
static void mt6628_power_off(struct mt6628_wmt *w) { w->powered=false; poweroffs++; }
static int mt6628_xfer(struct mt6628_wmt *w, const u8 *c, size_t n, const u8 *e, size_t m) {
    (void)w; assert(n==6 && m==5 && c[0]==1 && c[1]==6 && c[4]==0);
    assert(e[0]==2 && e[1]==6 && e[4]==0); return control_error;
}
'''
tests = r'''
static void feed(struct mt6628_wmt *w, const u8 *p, size_t n) {
    while(n--) mt6628_parse_byte(w,*p++);
}
static int wait_for_completion_timeout(int *c, int timeout) {
    (void)timeout;
    if (ack_after && writes >= ack_after) {
        u8 a[]={0x80|active->tx_seq,0,0,0}; a[3]=a[0];
        feed(active,a,4);
    }
    return *c;
}
static int delivered, packets;
static struct mt6628_h4 stream;
static void receive(void *ctx, const u8 *p, size_t n) {
    (void)ctx; delivered++;
    while(n--) { int r=mt6628_h4_byte(&stream,*p++); assert(r>=0); packets+=r; }
}
static struct mt6628_wmt fresh(void) {
    struct mt6628_wmt w={.stp_mode=1,.rx_ack=7,.bt_receive=receive};
    writes=ack_after=uart_error=delivered=packets=0; memset(&stream,0,sizeof(stream));
    return w;
}
static size_t frame(u8 *out, u8 seq, u8 ack, u8 type, const u8 *p, size_t n) {
    out[0]=0x80|(seq<<3)|ack; out[1]=(type<<4)|(n>>8); out[2]=n;
    out[3]=out[0]+out[1]+out[2]; memcpy(out+4,p,n);
    u16 crc=crc16(0,p,n); out[4+n]=crc; out[5+n]=crc>>8; return n+6;
}
int main(void) {
    const u8 event[]={4,0x0e,4,1,3,0x0c,0};
    const u8 command[]={1,3,0x0c,0};
    u8 wire[4096]; size_t n;
    struct mt6628_wmt w=fresh();
    assert(crc16(0,(const u8 *)"123456789",9)==0xbb3d);
    n=frame(wire,0,7,0,event,sizeof(event));
    feed(&w,wire,n); assert(delivered==1 && packets==1 && w.rx_ack==0);
    feed(&w,wire,n); assert(delivered==1 && w.ack_work==2); /* duplicate */
    n=frame(wire,2,7,0,event,sizeof(event)); feed(&w,wire,n);
    assert(delivered==1 && w.rx_ack==0); /* out of order */
    n=frame(wire,1,7,0,event,sizeof(event)); wire[n-1]^=1; feed(&w,wire,n);
    assert(delivered==1 && w.rx_ack==0); /* bad CRC */
    wire[n-1]^=1; wire[3]^=1; feed(&w,wire,n); assert(delivered==1);
    for(size_t split=1;split<sizeof(event);split++) {
        w=fresh(); n=frame(wire,0,7,0,event,split); feed(&w,wire,n);
        assert(!packets); n=frame(wire,1,7,0,event+split,sizeof(event)-split);
        feed(&w,wire,n); assert(packets==1);
    }
    w=fresh(); u8 both[14]; memcpy(both,event,7); memcpy(both+7,event,7);
    n=frame(wire,0,7,0,both,14); feed(&w,wire,n); assert(packets==2);
    for(int i=1;i<24;i++) {
        n=frame(wire,i&7,7,0,event,7); feed(&w,wire,n);
    }
    assert(packets==25 && w.rx_ack==7); /* sequence wrap */
    w=fresh(); const u8 evt[]={2,6,1,0,0};
    n=frame(wire,0,7,4,evt,5); feed(&w,wire,n);
    assert(w.response && w.response_len==5 && !delivered);
    /* Header-only ACK, and back-to-back payload (no phantom CRC consumed). */
    w=fresh(); w.tx_pending=true; const u8 ack[]={0x80,0,0,0x80};
    feed(&w,ack,4); assert(w.tx_ack && !w.tx_pending);
    n=frame(wire,0,0,0,event,7); feed(&w,wire,n); assert(packets==1);
    w=fresh(); ack_after=1;
    assert(!mt6628_stp_send(&w,0,command,4));
    assert(writes==1 && w.tx_seq==1 && last_wire[0]==0x87 && last_len==10);
    w=fresh(); ack_after=2;
    assert(!mt6628_stp_send(&w,0,command,4) && writes==2 && w.tx_seq==1);
    w=fresh(); assert(mt6628_stp_send(&w,0,command,4)==-ETIMEDOUT);
    assert(writes==3 && w.tx_failed && w.tx_seq==0);
    assert(mt6628_stp_send(&w,0,command,4)==-EIO && writes==3);
    w=fresh(); uart_error=-EIO;
    assert(mt6628_stp_send(&w,0,command,4)==-EIO && writes==1 && w.tx_failed);
    w=fresh(); w.stp_mode=0;
    assert(!mt6628_stp_send(&w,4,command,4) && writes==1 && w.tx_seq==0);
    assert(last_wire[0]==0x80 && last_wire[1]==0x40 && !last_wire[3]);
    /* H4 ACL little endian length, SCO, empty events, overflow, unknown type. */
    memset(&stream,0,sizeof(stream));
    u8 mixed[]={2,1,0,2,0,0xaa,0xbb,3,1,0,1,0xcc,4,0xff,0}; int count=0;
    for(size_t i=0;i<sizeof(mixed);i++) count+=mt6628_h4_byte(&stream,mixed[i]);
    assert(count==3);
    u8 huge[]={2,0,0,0xff,0xff};
    for(size_t i=0;i<4;i++) assert(mt6628_h4_byte(&stream,huge[i])==0);
    assert(mt6628_h4_byte(&stream,huge[4])==-1);
    assert(mt6628_h4_byte(&stream,4)==-1);
    memset(&stream,0,sizeof(stream)); assert(mt6628_h4_byte(&stream,0x55)==-1);
    /* Shared chip lifetime: successful and failed BT off leave Wi-Fi powered. */
    w=fresh(); w.users=2; w.initialized=w.powered=true; mt6628_global=&w;
    assert(!mt6628_bt_control(true) && w.users==3 && w.bt_enabled);
    assert(!mt6628_bt_control(true) && w.users==3); /* repeated open */
    control_error=-ETIMEDOUT;
    assert(mt6628_bt_control(false)==-ETIMEDOUT && w.users==3 && w.bt_enabled);
    control_error=0;
    assert(!mt6628_bt_control(false) && w.users==2 && !w.bt_enabled);
    assert(!mt6628_bt_control(false) && w.users==2 && w.powered && !poweroffs);
    control_error=-EIO;
    assert(mt6628_bt_control(true)==-EIO && w.users==2 && !w.bt_enabled && !poweroffs);
    mt6628_global=NULL; assert(mt6628_bt_control(true)==-ENODEV);
    puts("PASS: actual STP RX/TX, ACK/retry/failure, wrap, H4 split/coalesce/bounds");
}
'''
parts = [shim, parser, state]
for name in ("mt6628_rx_ack", "mt6628_parser_reset", "mt6628_deliver_packet", "mt6628_parse_byte", "mt6628_stp_send", "mt6628_bt_control"):
    parts.append(function(name))
parts.append(tests)
with tempfile.TemporaryDirectory(prefix="mt6628-test-") as tmp:
    c = Path(tmp) / "test.c"
    c.write_text("\n".join(parts))
    binary = Path(tmp) / "test"
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-g", "-I", str(root), str(c), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
