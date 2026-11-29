/*
 * SPDX-License-Identifier: APSL-2.0
 * WPA3-SAE portions from dekefake/hackios-op8pro 37f3812.
 */
/*
 * WPA2 with a passphrase, as a station sees it: the key a name and a passphrase make, and the
 * four-way handshake in which an access point and a station prove that key to each other and
 * arrive at the keys their frames are ciphered with (IEEE 802.11-2020, 12.7; RSN, AKM "PSK",
 * key descriptor version 2: HMAC-SHA1 and the AES key wrap). lx_wpa.c is the arithmetic and
 * nothing else -- no radio, no kernel --, so that it runs on the machine the kernel is built on
 * (tools/wpa-test) as it runs in the kernel.
 */
#ifndef _LX_WPA_H_
#define _LX_WPA_H_

/* The key ("PMK") of a network's name and passphrase: 32 bytes. Slow on purpose: 8192 rounds of HMAC-SHA1. */
void lx_wpa_pmk(const unsigned char *passphrase, unsigned passphrase_length, const unsigned char *name, unsigned name_length,
    unsigned char pmk[32]);

#define LX_WPA_AKM_SAE 8

struct lx_wpa {
	unsigned akm;
	unsigned char pmk[32];
	unsigned char own[6], peer[6];		/* the station's address and the access point's */
	unsigned char own_nonce[32];		/* 32 bytes nobody can guess, fresh for every handshake */
	const unsigned char *rsn;		/* the station's RSN element as its association request had it ... */
	unsigned rsn_length;			/* ... which goes into message 2 */
	const unsigned char *peer_rsn, *peer_rsnxe;
	unsigned peer_rsn_length, peer_rsnxe_length;
	/* from here on: lx_wpa.c's */
	unsigned char peer_nonce[32];
	unsigned char kck[16], kek[16];		/* the keys the handshake's own messages are signed and ciphered with */
	unsigned pairwise_length;			/* 16 for CCMP, 32 for TKIP */
	unsigned descriptor_version;		/* 2: HMAC-SHA1/AES wrap; 1: HMAC-MD5/RC4 */
	unsigned char replay[8];		/* the counter of the last message accepted */
	int have_keys, replay_known;
	/* what comes out of it */
	unsigned char pairwise[32];		/* temporal key, and TKIP's two MIC keys when present */
	unsigned char group[32];		/* the key the access point sends to everybody with ("GTK") ... */
	unsigned group_length, group_index;	/* ... its length, and its number (1 to 3) */
	unsigned char group_counter[8];		/* ... and the packet number its frames have got to ("RSC") */
	unsigned char igtk[16], igtk_counter[6];
	unsigned igtk_index, have_igtk;
};

/*
 * What a message of the handshake (an EAPOL frame: what follows the Ethernet header of a frame
 * of type 0x888e) calls for. `reply` has room for LX_WPA_REPLY_MOST bytes.
 */
#define LX_WPA_REPLY_MOST	256
enum {
	LX_WPA_BAD = -1,		/* not a message that can be answered: *why says what was wrong with it */
	LX_WPA_NOTHING = 0,		/* not for us to answer (not a key message) */
	LX_WPA_ANSWER = 1,		/* message 1: send the reply (message 2) */
	LX_WPA_KEYS = 2,		/* message 3: send the reply (message 4), then both keys are to be used */
	LX_WPA_GROUP = 3,		/* a new group key later on: send the reply, then use the new group key */
};
int lx_wpa_message(struct lx_wpa *wpa, const unsigned char *message, unsigned length, unsigned char *reply,
    unsigned *reply_length, const char **why);

/* The primitives, for lx_sae.c and the protection of management frames: several pieces hashed one after another. */
void lx_wpa_hmac_sha256(const unsigned char *key, unsigned key_length, const unsigned char *const pieces[],
    const unsigned lengths[], unsigned count, unsigned char digest[32]);
void lx_wpa_kdf_sha256(const unsigned char *key, unsigned key_length, const char *label, const unsigned char *context,
    unsigned context_length, unsigned char *out, unsigned bits);
void lx_wpa_cmac(const unsigned char key[16], const unsigned char *const pieces[], const unsigned lengths[], unsigned count,
    unsigned char mac[16]);

#endif
