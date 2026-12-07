#!/usr/bin/env python3
# Adapted from xiongnemo/hakios-alioth 3870751.
# RSSI timer stand-ins adapted from xiongnemo/hakios-alioth 3a90934.
"""Run the actual Munch station queue and Apple80211 ioctls against a fake radio.

No SDK, firmware or phone required. Kernel sleeps yield to the deterministic
test scheduler; radio hooks inject Settings actions while a join is in flight.
This tests the control path, not RF, wifid, DHCP or the Settings UI itself.
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
FILES = ROOT / 'xnu/files'
DRIVERS = ROOT / 'drivers/wifi'

PRELUDE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <setjmp.h>
#include <sys/types.h>
#ifndef EAUTH
#define EAUTH 80
#endif
#define KERNEL 1
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define Z_WAITOK 1
#define Z_ZERO 2
#define LCK_SLEEP_DEFAULT 0
#define THREAD_UNINT 0
#define KERN_SUCCESS 0
#define NSEC_PER_MSEC 1000000ull
#ifndef USER_ADDR_NULL
#define USER_ADDR_NULL 0
#endif
#define KEV_VENDOR_APPLE 1
#define KEV_IEEE80211_CLASS 6
#ifndef __DECONST
#define __DECONST(t,p) ((t)(uintptr_t)(p))
#endif
#undef __printflike
#define __printflike(a,b)
#define LCK_GRP_DECLARE(n,s) int n __attribute__((unused))
#define LCK_MTX_DECLARE(n,g) int n
typedef int errno_t;
#ifndef __APPLE__
typedef uintptr_t user_addr_t;
#endif
typedef void *event_t;
typedef int thread_t;
typedef int wait_result_t;
static jmp_buf idle;
static uint64_t now;
static bool settings_enabled = true, rssi_enabled;
static unsigned events[64];
static uint8_t rssi_payload[180];
static int quiet_printf(const char *format, ...) {(void)format; return 0;}
#define printf quiet_printf
static void hakios_wifi_tell(const char *format, ...) {(void)format;}
static void hakios_tl(const char *format, ...) {(void)format;}
static void *kalloc_data(size_t n, int flags) {return flags & Z_ZERO ? calloc(1,n) : malloc(n);}
static void kfree_data(void *p, size_t n) {(void)n; free(p);}
static void lck_mtx_lock(int *m) {assert(!*m); *m=1;}
static void lck_mtx_unlock(int *m) {assert(*m); *m=0;}
static void lck_mtx_sleep(int *m,int a,event_t e,int b) {(void)a;(void)e;(void)b;*m=0;longjmp(idle,1);}
static void lck_mtx_sleep_deadline(int *m,int a,event_t e,int b,uint64_t d) {(void)d;lck_mtx_sleep(m,a,e,b);}
static void thread_wakeup(event_t e) {(void)e;}
static int kernel_thread_start(void (*f)(void *,wait_result_t),void *p,thread_t *t) {(void)f;(void)p;*t=1;return 0;}
void thread_set_thread_name(thread_t t,const char *n) {(void)t;(void)n;}
static void thread_deallocate(thread_t t) {(void)t;}
static void nanoseconds_to_absolutetime(uint64_t n,uint64_t *v) {*v=n;}
/* Stand-ins for the five-second Apple80211 signal timer. */
#define NSEC_PER_SEC 1000000000ull
typedef void *thread_call_param_t;
struct fake_timer {
 void (*run)(thread_call_param_t, thread_call_param_t);
 thread_call_param_t context, generation;
 bool pending;
 uint64_t deadline;
};
typedef struct fake_timer *thread_call_t;
static struct fake_timer signal_timer;
static thread_call_t thread_call_allocate(void (*f)(thread_call_param_t, thread_call_param_t), thread_call_param_t context) {
 signal_timer.run = f;
 signal_timer.context = context;
 return &signal_timer;
}
static bool thread_call_enter1_delayed(thread_call_t timer, thread_call_param_t generation, uint64_t deadline) {
 bool pending = timer->pending;
 timer->deadline = deadline;
 timer->generation = generation;
 timer->pending = true;
 return pending;
}
static bool thread_call_enter(thread_call_t timer) {return thread_call_enter1_delayed(timer, NULL, now);}
static bool thread_call_cancel(thread_call_t timer) {
 bool pending = timer->pending;
 timer->pending = false;
 return pending;
}
static void run_timers(void) {
 if (signal_timer.pending && signal_timer.deadline <= now) {
  signal_timer.pending = false;
  signal_timer.run(signal_timer.context, signal_timer.generation);
 }
}
static void clock_interval_to_deadline(uint32_t n,uint64_t scale,uint64_t *d) {*d=now+n*scale;}
static uint64_t mach_absolute_time(void) {return now;}
static bool PE_parse_boot_argn(const char *n,void *v,int size) {
 if(strcmp(n,"wifi_settings")==0 && size==(int)sizeof(uint32_t)) {
  *(uint32_t *)v=settings_enabled;
  return true;
 }
 if (strcmp(n, "wifi_rssi_event") == 0 && size == (int)sizeof(uint32_t)) {
  *(uint32_t *)v = rssi_enabled;
  return true;
 }
 return false;
}
#define PRIV_NET_INTERFACE_CONTROL 1
static void *kauth_cred_get(void) {return NULL;}
static int priv_check_cred(void *c,int privilege,int flags) {(void)c;(void)privilege;(void)flags;return 0;}
static uint32_t hakios_wifi_option(const char *option) {(void)option;return 1;}
static bool hakios_soc_is(const char *soc) {return strcmp(soc,"sm8250")==0;}
static int copyin(user_addr_t p,void *v,size_t n) {if(!p)return EFAULT;memcpy(v,(void *)p,n);return 0;}
static int copyout(const void *v,user_addr_t p,size_t n) {if(!p)return EFAULT;memcpy((void *)p,v,n);return 0;}
#define memset_s mock_memset_s
static int mock_memset_s(void *p,size_t n,int v,size_t count) {assert(count<=n);memset(p,v,count);return 0;}
static void proc_selfname(char *s,size_t n) {snprintf(s,n,"wifi-test");}
#define strlcat mock_strlcat
static size_t mock_strlcat(char *d,const char *s,size_t n) {
 size_t a=strnlen(d,n),b=strlen(s);if(a<n){size_t k=b<n-a-1?b:n-a-1;memcpy(d+a,s,k);d[a+k]=0;}return a+b;
}
struct kev_msg {unsigned vendor_code,kev_class,kev_subclass,event_code;struct {unsigned data_length;void *data_ptr;} dv[5];};
static int kev_post_msg(struct kev_msg *m) {
 assert(m->event_code < 64);
 events[m->event_code]++;
 if (m->event_code == 39) {
  assert(m->vendor_code == 1 && m->kev_class == 6 && m->kev_subclass == 1);
  assert(m->dv[0].data_length == 16 && memcmp(m->dv[0].data_ptr, "en0", 4) == 0);
  assert(m->dv[1].data_length == sizeof(rssi_payload));
  memcpy(rssi_payload, m->dv[1].data_ptr, sizeof(rssi_payload));
 }
 return 0;
}
'''

TESTS = r'''
static struct hakios_sta_state radio;
static struct hakios_sta_join next_join;
static unsigned join_calls, scan_calls, power_off_calls, power_on_calls;
static int join_error, scan_error, during_join;
static int radio_power(bool on) {memset(&radio,0,sizeof(radio));radio.phase=on?HAKIOS_STA_IDLE:HAKIOS_STA_OFF;if(on)power_on_calls++;else power_off_calls++;return 0;}
static void radio_state(struct hakios_sta_state *s) {*s=radio;}
static int radio_leave(void) {radio.phase=HAKIOS_STA_IDLE;return 0;}
static int radio_join(const struct hakios_sta_join *j) {
 join_calls++;
 radio.phase=join_error?HAKIOS_STA_IDLE:HAKIOS_STA_JOINED;
 memcpy(radio.bss.ssid,j->ssid,j->ssid_length);radio.bss.ssid_length=j->ssid_length;
 radio.bss.capability=j->security==HAKIOS_STA_OPEN?0:0x10;
 radio.auth_upper=j->auth_upper;
 radio.bss.rssi=-52;
 if(during_join==1){during_join=0;assert(hakios_sta_ask_join(&next_join)==0);}
 if(during_join==2){during_join=0;assert(hakios_sta_ask_power(false)==0);}
 if(during_join==3){during_join=0;assert(hakios_sta_ask_leave()==0);}
 return join_error;
}
static int radio_scan(const struct hakios_sta_scan *s) {(void)s;scan_calls++;return scan_error;}
static void radio_heard(void (*each)(const struct hakios_sta_bss *,void *),void *p) {
 struct hakios_sta_bss b={.ssid_length=1,.ssid={'N'},.frequency=5180,.rssi=-40};
 each(&b,p);
 /* A reader during publication must still see the complete previous scan. */
 struct hakios_sta_bss old;assert(hakios_sta_heard(0,&old));assert(old.ssid[0]=='O');
 b.ssid[0]='M';each(&b,p);
}
static unsigned radio_channels(struct hakios_sta_channel *c,unsigned n) {assert(n);c[0].frequency=5180;return 1;}
static const struct hakios_sta_ops fake_ops={.power=radio_power,.scan=radio_scan,.heard=radio_heard,
 .join=radio_join,.leave=radio_leave,.state=radio_state,.channels=radio_channels};
static void drain(void) {if(!setjmp(idle))sta_runs(NULL,0);}
static struct hakios_sta_join network(char name) {
 struct hakios_sta_join j={.ssid_length=1,.ssid={name},.security=HAKIOS_STA_WPA2_PSK,
 .auth_upper=8,.passphrase_length=8,.passphrase={'t','e','s','t','p','a','s','s'}};return j;
}
static void reset(void) {
 sta_ops=&fake_ops;sta_on=true;sta_calls=false;sta_reads=0;
 asked_power=asked_scan=asked_join=asked_leave=asked_power_off=asked_join_report=false;
 memset(&standing,0,sizeof(standing));memset(&fallback,0,sizeof(fallback));
 memset(standings,0,sizeof(standings));memset(&asked_join_what,0,sizeof(asked_join_what));
 standing_count=standing_index=0;retry_at=retry_count=0;retry_blocked=retry_off=false;retry_checked=true;
 join_calls=scan_calls=power_off_calls=power_on_calls=0;join_error=scan_error=during_join=0;intent=active_join_intent=join_intent=now=0;
 memset(&radio,0,sizeof(radio));memset(events,0,sizeof(events));
 join_result=result_next=0;join_pending=assoc_told=false;heard_count=heard_next=0;
}
static int ioctl_request(bool write,int type,void *data,unsigned size,int *value) {
 struct apple80211req r={.req_if_name="en0",.req_type=type,.req_data=(uintptr_t)data,.req_len=size};
 int e=hakios_apple80211_ioctl(write?SIOCSA80211:SIOCGA80211,&r);if(value)*value=r.req_val;return e;
}
static void select_network(char name) {
 struct apple80211_assoc a={.version=1,.mode=1,.auth_lower=1,.auth_upper=8,.ssid_length=1,.ssid={name},
 .key_length=8,.key_cipher=CIPHER_PASSPHRASE,.key={'t','e','s','t','p','a','s','s'}};
 assert(ioctl_request(true,20,&a,sizeof(a),NULL)==0);
}
static void test_rssi_notification(void) {
 reset();
 select_network('S');
 drain();
 assert(events[39] == 0);
 run_timers();
 assert(events[39] == 1 && rssi_payload[8] == 0);

 reset();
 rssi_enabled = true;
 select_network('S');
 drain();
 assert(events[39] == 1);
 int32_t rssi;
 int16_t snr, noise;
 memcpy(&rssi, rssi_payload + 4, sizeof(rssi));
 memcpy(&snr, rssi_payload + 12, sizeof(snr));
 memcpy(&noise, rssi_payload + 16, sizeof(noise));
 assert(rssi_payload[0] == 1 && rssi == -52);
 assert(rssi_payload[8] == 1 && (int8_t)rssi_payload[9] == -52 && (int8_t)rssi_payload[10] == -52);
 assert(rssi_payload[11] == 1 && snr == 43 && rssi_payload[14] == 1 && noise == -95);
 for (unsigned i = 18; i < sizeof(rssi_payload); ++i) {
  assert(rssi_payload[i] == 0);
 }
 now = 4999999999ull;
 run_timers();
 assert(events[39] == 1);
 now++;
 radio.bss.rssi = -63;
 run_timers();
 memcpy(&rssi, rssi_payload + 4, sizeof(rssi));
 assert(events[39] == 2 && rssi == -63);
 now += 5000000000ull;
 radio.bss.rssi = 0;
 run_timers();
 assert(events[39] == 2);
 now += 5000000000ull;
 radio.bss.rssi = -55;
 run_timers();
 assert(events[39] == 3);
 assert(hakios_sta_ask_power(false) == 0);
 drain();
 now += 5000000000ull;
 run_timers();
 assert(events[39] == 3);
 assert(hakios_sta_ask_power(true) == 0);
 drain();
 assert(events[39] == 4);
 thread_call_param_t previous = signal_timer.generation;
 /* A delayed call already executing when its link disappears cannot post for the new link. */
 assert(hakios_sta_ask_power(false) == 0 && hakios_sta_ask_power(true) == 0);
 drain();
 assert(events[39] == 5);
 signal_timer.run(signal_timer.context, previous);
 assert(events[39] == 5);
 now += 5000000000ull;
 run_timers();
 assert(events[39] == 6);
 rssi_enabled = false;
}
int main(void) {
 heard=calloc(HEARD_MOST,sizeof(*heard));scanned=calloc(HEARD_MOST,sizeof(*scanned));assert(heard&&scanned);
 /* Settings selection becomes the reconnect target, replacing boot-file choices. */
 reset();struct hakios_sta_join boot[2]={network('A'),network('B')};
 assert(hakios_sta_ask_join_standing_list(boot,2)==0);drain();assert(standing_count==2);
 select_network('C');drain();assert(standing.ssid[0]=='C'&&standing_count==0&&join_result==1);
 hakios_sta_lost(ECONNRESET);assert(retry_at);now=retry_at;drain();assert(join_calls==3&&standing.ssid[0]=='C');
 unsigned reports=events[EVENT_ASSOC_DONE];assert(hakios_sta_ask_power(false)==0);drain();
 assert(hakios_sta_ask_power(true)==0);drain();assert(standing.ssid[0]=='C'&&radio.phase==HAKIOS_STA_JOINED);
 assert(events[EVENT_ASSOC_DONE]==reports);
 /* Off/on accepted before the station thread next runs still powers down then up. */
 assert(hakios_sta_ask_power(false)==0);assert(hakios_sta_ask_power(true)==0);drain();
 assert(power_off_calls==2&&power_on_calls==2&&radio.bss.ssid[0]=='C');
 /* Wrong password remains the result of the user request, even after fallback succeeds. */
 select_network('D');join_error=EAUTH;
 /* Fault-inject the user attempt, then let the queued fallback succeed. */
 test_fail_left=1;join_error=0;drain();assert(join_result==9&&standing.ssid[0]=='C'&&radio.phase==HAKIOS_STA_JOINED);
 select_network('D');join_error=EAUTH;drain();assert(join_result==21);join_error=0;
 now=retry_at;drain();assert(join_result==21&&standing.ssid[0]=='C');
 /* A newer selection queued during a slow join wins; the old result isn't reported. */
 reset();next_join=network('B');select_network('A');during_join=1;drain();
 assert(join_calls==2&&standing.ssid[0]=='B'&&events[EVENT_ASSOC_DONE]==1);
 reset();select_network('A');during_join=2;drain();
 assert(!sta_on&&!standing.ssid_length&&!retry_at&&!events[EVENT_ASSOC_DONE]);
 reset();select_network('A');during_join=3;drain();assert(!standing.ssid_length&&!retry_at&&!events[EVENT_ASSOC_DONE]);
 /* Leaving/forgetting cannot resurrect the old standing network after off/on. */
 reset();select_network('A');drain();assert(hakios_sta_ask_leave()==0);drain();
 assert(hakios_sta_ask_power(false)==0);drain();assert(hakios_sta_ask_power(true)==0);drain();assert(join_calls==1);
 /* Scan readers see an old complete list until a new complete list is published. */
 reset();heard_count=1;heard[0]=(struct hakios_sta_bss){.ssid_length=1,.ssid={'O'}};
 struct apple80211_scan_request s={.version=1,.scan_type=1};
 assert(ioctl_request(true,10,&s,sizeof(s),NULL)==0);drain();assert(heard_count==2&&heard[0].ssid[0]=='N');
 struct apple80211_scan_result b={.elements_length=1024};
 assert(ioctl_request(false,11,&b,sizeof(b),NULL)==0&&b.ssid[0]=='N');
 assert(ioctl_request(false,11,&b,sizeof(b),NULL)==0&&b.ssid[0]=='M');
 assert(ioctl_request(false,11,&b,sizeof(b),NULL)==EIO);
 scan_error=ETIMEDOUT;assert(ioctl_request(true,10,&s,sizeof(s),NULL)==0);drain();assert(heard_count==2);
 s.ssid_length=33;assert(ioctl_request(true,10,&s,sizeof(s),NULL)==EINVAL);
 s.ssid_length=0;s.channel_count=401;assert(ioctl_request(true,10,&s,sizeof(s),NULL)==EINVAL);
 /* Open networks aren't reported to wifid as WPA2; missing WPA2 passwords aren't open joins. */
 struct apple80211_assoc a={.ssid_length=1,.ssid={'O'},.auth_upper=0};
 assert(ioctl_request(true,20,&a,sizeof(a),NULL)==0);drain();
 struct {uint32_t version,lower,upper,extended;} auth;
 assert(ioctl_request(false,2,&auth,sizeof(auth),NULL)==0&&auth.upper==0);
 a.auth_upper=8;assert(ioctl_request(true,20,&a,sizeof(a),NULL)==EINVAL);
 a.key_cipher=CIPHER_PMK;a.key_length=32;memset(a.key,1,32);
 assert(ioctl_request(true,20,&a,sizeof(a),NULL)==0);drain();assert(standing.security==HAKIOS_STA_WPA2_PSK);
 assert(ioctl_request(true,10,NULL,sizeof(s),NULL)==EFAULT);
 /* Background enterprise associations still complete/clear their early notification. */
 reset();hakios_apple80211_event(HAKIOS_STA_ASSOCIATED,0,intent);assert(assoc_told);
 hakios_apple80211_event(HAKIOS_STA_JOIN_DONE,EAUTH,intent);assert(!assoc_told&&events[EVENT_LINK_CHANGED]==1);
 reset();select_network('A');assert(join_pending);
 assert(ioctl_request(true,22,NULL,0,NULL)==0);assert(!join_pending);drain();assert(!join_calls);
 reset();select_network('A');struct {uint32_t version,radios,state[4];} off={.version=1,.radios=1};
 assert(ioctl_request(true,19,&off,sizeof(off),NULL)==0);assert(!join_pending);drain();assert(!join_calls);
 /* wifi_settings=0 leaves the old behavior available. */
 test_rssi_notification();
 reset();settings_enabled=false;select_network('K');drain();
 assert(hakios_sta_ask_power(false)==0);drain();assert(hakios_sta_ask_power(true)==0);drain();
 assert(radio.phase==HAKIOS_STA_IDLE&&join_calls==1);
 free(heard);free(scanned);puts("PASS: Munch Wi-Fi Settings and RSSI control-path regressions");return 0;
}
'''


def without_includes(path):
    return re.sub(r'^#include .*\n', '', path.read_text(), flags=re.M)


with tempfile.TemporaryDirectory(prefix='munch-wifi-') as tmp:
    source = Path(tmp) / 'wifi.c'
    source.write_text(PRELUDE + (FILES / 'bsd/sys/hakios.sta.h').read_text() +
                      without_includes(DRIVERS / 'hakios.sta.c') +
                      without_includes(DRIVERS / 'hakios.apple80211.c') + TESTS)
    binary = Path(tmp) / 'wifi-test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-function', '-Wno-format', '-fsanitize=address,undefined', '-g',
                    str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)

    # Exercise both package modes with the assembler's actual argument and payload builders.
    assembly_path = ROOT / 'devices/munch/kit/assemble.sh'
    assembly = assembly_path.read_text()
    blocks = re.findall(r"<<'EOF'\n(.*?)\nEOF", assembly, flags=re.S)
    builder, = [block for block in blocks if 'args, wifi_file, wifi_rssi_event = sys.argv[1:]' in block]
    launcher, output, root, payload = [Path(tmp) / name for name in
                                      ('launcher', 'boot-ios.ps1', 'root.apfs', 'payload')]
    launcher.write_text("$allowedKeys = @('wifi','jb')\n", encoding='utf-8-sig')
    root.write_bytes(b'test-root')
    payload_builder = re.search(r'^write_run_payload\(\) \{.*?^}', assembly, re.M | re.S).group()
    prebuilt = Path(tmp) / 'prebuilt'
    prebuilt.mkdir()
    (prebuilt / 'kernel-munch.bin').write_bytes(b'test-kernel')
    for value, rssi_event in (('0', '1'), ('1', '0')):
        args = subprocess.run([sys.executable, '-c', builder, str(launcher), str(output),
                               'wifi=1 wifi_file=1 wifi_file=0 wifi_rssi_event=0 wifi_rssi_event=1',
                               value, rssi_event],
                              check=True, capture_output=True, text=True).stdout.strip()
        assert args == f'wifi=1 wifi_file={value} wifi_rssi_event={rssi_event}'
        staged = output.read_text(encoding='utf-8-sig')
        assert staged.count("'wifi_file'") == staged.count("'wifi_rssi_event'") == 1
        assert launcher.read_text(encoding='utf-8-sig') == "$allowedKeys = @('wifi','jb')\n"
        env = dict(os.environ, ROOT=str(ROOT), KIT=tmp, U=tmp, kver='test-kernel-version')
        subprocess.run(['bash', '-ec', payload_builder + '\nwrite_run_payload "$1" "$2"',
                        'wifi-test', str(payload), args], env=env, check=True)
        assert payload.read_bytes().count(b'wifi_file=') == 1
        assert payload.read_bytes().count(b'wifi_rssi_event=') == 1
        assert f'wifi_file={value}'.encode() in payload.read_bytes()
        assert f'wifi_rssi_event={rssi_event}'.encode() in payload.read_bytes()

    invalid = subprocess.run(['bash', str(assembly_path)], env=dict(os.environ, WIFI_SETUP='invalid'),
                             capture_output=True)
    assert invalid.returncode == 1 and b'WIFI_SETUP must be' in invalid.stderr
    invalid = subprocess.run(['bash', str(assembly_path)],
                             env=dict(os.environ, WIFI_SETUP='settings', WIFI_RSSI_EVENT='invalid'),
                             capture_output=True)
    assert invalid.returncode == 1 and b'WIFI_RSSI_EVENT must be' in invalid.stderr

    # A cached credential must be omitted in Settings mode and with SHARE=1.
    build = (ROOT / 'userland/build.sh').read_text()
    stage = build.split('# The boot-time network goes only into the private RAM image', 1)[1]
    stage = stage[stage.index('\n'):stage.index('# The POCO F4')]
    firmware, image = Path(tmp) / 'fw-wifi', Path(tmp) / 'userland'
    firmware.mkdir()
    (image / 'root/fw').mkdir(parents=True)
    (firmware / 'amss20.bin').touch()
    (firmware / 'network').write_text('test-network\ntest-password\n')
    for include, share, copied in (('1', '', True), ('0', '', False), ('1', '1', False)):
        (image / 'root/fw/network').touch()
        subprocess.run(['bash', '-ec', stage], cwd=image,
                       env=dict(os.environ, INCLUDE_WIFI_NETWORK=include, SHARE=share), check=True)
        assert (image / 'root/fw/network').is_file() == copied
        if copied:
            assert (image / 'root/fw/network').stat().st_mode & 0o777 == 0o600
    print('PASS: Wi-Fi package payloads and credential staging')

