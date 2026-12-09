/* SPDX-License-Identifier: BSD-2-Clause
 * Based on xiongnemo/hakios-alioth c370eeb and 0cdc7a6, call audio by @otaviomorais (issue #7).
 */
#define MCA_RX_PORT 0x1004u     /* TERT_MI2S_RX */
#define MCA_TX_PORT 0xb037u     /* TX_CDC_DMA_TX_3: hakios.mic.c's */
struct mca_config {
 uint32_t vsid, tx_topology, rx_topology, cvp_version, volume_steps, stage, rate, bits;
};
static struct {
 uint16_t mvm, cvs, cvp, apr_port;
 unsigned cvd;
 bool route, attached, started, unknown;
 enum munch_call_route output;
 struct mca_config config;
} mca_session;

/* q6voice.c: voice_get_idx_for_session(). Keep the original sender for custom VSIDs
 * without a known passive path. The mailbox is configured independently by voice_mhi. */
static uint16_t mca_session_port(uint32_t vsid)
{
 switch (vsid) {
 case 0x10c01000: return 0; /* primary circuit-switched voice */
 case 0x10c02000: return 2; /* VoLTE */
 case 0x10dc1000: return 3; /* Voice2 */
 case 0x10803000: return 4; /* QChat */
 case 0x10002000: return 5; /* VoWLAN */
 case 0x11c05000: return 6; /* VoiceMMode1 */
 case 0x11dc5000: return 7; /* VoiceMMode2 */
 default: return MCA_MAILBOX_PORT;
 }
}

static int mca_cmd(uint8_t service, uint16_t port, uint32_t opcode, const void *data, uint32_t bytes)
{
 struct mca_reply reply;
 return munch_call_apr(service, mca_session.apr_port, port, opcode, data, bytes, &reply);
}
static int mca_create(uint8_t service, uint32_t opcode, const void *p, uint32_t n, uint16_t *handle)
{
 struct mca_reply reply;
 int error = munch_call_apr(service, mca_session.apr_port, 0, opcode, p, n, &reply);
 if (!error && reply.port == 0) error = EPROTO;
 if (!error) *handle = reply.port;
 else if (error == ETIMEDOUT || error == EPROTO) mca_session.unknown = true;
 return error;
}
static int mca_module_param(uint32_t module, uint32_t id, const void *data, uint16_t n)
{
 struct {
  uint32_t address_low, address_high, handle, size;
  uint32_t module, id; uint16_t bytes, reserved;
  uint8_t data[96];
 } __attribute__((packed)) p = { 0, 0, 0, (uint32_t)(12 + n), module, id, n, 0, {0} };
 if (n > sizeof(p.data)) return EMSGSIZE;
 memcpy(p.data, data, n);
 return mca_cmd(11, mca_session.cvp, 0x1133d, &p, 28u + n);
}
static int mca_param(uint32_t id, const void *data, uint16_t n)
{
 return mca_module_param(0x1316e, id, data, n);
}
/* The vocproc's formats: TX mono, RX stereo (the port is), the mono downlink in both channels. */
static int mca_formats(uint16_t gain)
{
 int error;
 const unsigned rx_channels = 2;
 if (mca_session.cvd < 22) return 0;
 if (mca_session.config.cvp_version < 2) {
  uint16_t channels[2] = { 1, 1 }; /* vendor legacy command permits RX mono only */
  error = mca_cmd(11, mca_session.cvp, 0x13199, channels, sizeof(channels));
  if (error) return error;
 } else {
  for (unsigned tx = 0; tx < 3; tx++) {
   struct { uint32_t channels, bits; uint8_t map[32]; } p = { tx == 1 ? 1u : rx_channels, tx == 1 ? 16u : mca_session.config.bits, {1,0} };
   if (tx != 1) p.map[1] = 2;
   error = mca_param(tx == 2 ? 0x13290 : tx == 1 ? 0x1328e : 0x1328f, &p, sizeof(p));
   if (error) return error;
  }
 }
 if (mca_session.cvd >= 23) {
  for (unsigned tx = 0; tx < 2; tx++) {
   struct {
    uint32_t port; uint16_t channels, bits; uint32_t rate; uint8_t map[32];
   } __attribute__((packed)) p = { tx ? MCA_TX_PORT : MCA_RX_PORT, (uint16_t)(tx ? 1 : rx_channels), tx ? 16 : mca_session.config.bits, tx ? 48000 : mca_session.config.rate, {1,0} };
   if (!tx) p.map[1] = 2;
   error = mca_param(tx ? 0x13253 : 0x13254, &p, sizeof(p));
   if (error) return error;
  }
 }
 error = mca_cmd(11, mca_session.cvp, 0x13198, NULL, 0);
 if (error || mca_session.config.cvp_version < 2) return error;
 /* q6voice duplicates the mono vocproc input into both speaker channels. */
 struct {
  uint32_t index; uint16_t outputs, inputs, out_map[2], in_map, gain[2], reserved;
 } __attribute__((packed)) mixer = {0, 2, 1, {1,2}, 1, {gain,gain}, 0};
 error = mca_module_param(0x10912, 0x10342, &mixer, sizeof(mixer));
 if (error) return error;
 struct { uint32_t rate; uint16_t bits, channels, map[32]; } format = {mca_session.config.rate,(uint16_t)mca_session.config.bits,2,{1,2}};
 return mca_module_param(0x10912, 0x10913, &format, sizeof(format));
}
static int mca_set_mute(unsigned muted)
{
 uint16_t p[3] = {0, (uint16_t)muted, 20};
 return mca_cmd(10, mca_session.cvs, 0x1138b, p, sizeof(p));
}
static int mca_set_volume(unsigned percent)
{
 struct { uint16_t direction; uint32_t value; uint16_t ramp; } __attribute__((packed)) p = {
  1, (100 - percent) * mca_session.config.volume_steps / 100, 20 };
 int error = mca_cmd(11, mca_session.cvp, 0x112c2, &p, sizeof(p));
 /* The bounded mixer gain is applied separately. SET_STEP may require optional calibration. */
 if (error) MCA_LOG("volume step rc=%d; using CVP mixer attenuation\n", error);
 return munch_call_route_set(mca_session.output, percent);
}
/* Keep the AFE owner until firmware acknowledges teardown. A lost CREATE reply
 * leaves its handle unknown, so silence the output and latch off call audio.
 */
static int mca_session_stop(void)
{
 int error;
 if (mca_session.unknown) {
  if (mca_session.route) munch_call_route_quiet();
  return EBUSY;
 }
 if (mca_session.started) {
  error = mca_cmd(9, mca_session.mvm, 0x11192, NULL, 0);
  if (error) return error;
  mca_session.started = false;
 }
 if (mca_session.attached) {
  error = mca_cmd(9, mca_session.mvm, 0x1123f, &mca_session.cvp, 2);
  if (error) return error;
  mca_session.attached = false;
 }
 if (mca_session.cvp) {
  error = mca_cmd(11, mca_session.cvp, 0x1003c, NULL, 0);
  if (error) return error;
  mca_session.cvp = 0;
 }
 if (mca_session.cvs) {
  error = mca_cmd(10, mca_session.cvs, 0x1003c, NULL, 0);
  if (error) return error;
  mca_session.cvs = 0;
 }
 if (mca_session.mvm) {
  error = mca_cmd(9, mca_session.mvm, 0x1003c, NULL, 0);
  if (error) return error;
  mca_session.mvm = 0;
 }
 if (mca_session.route) {
  error = munch_call_route_release();
  if (error) return error;
  mca_session.route = false;
 }
 return 0;
}
/* Stage 2 stops with the passive sessions held and the media path untouched. */
static int mca_session_start(struct mca_config config, enum munch_call_route route, unsigned muted, unsigned volume, uint16_t gain)
{
 int error;
 struct mca_reply reply;
 char name[20] = {0};
 uint8_t dual = 1;
 struct {
  uint16_t direction, tx_port; uint32_t tx_topology;
  uint16_t rx_port; uint32_t rx_topology, profile, mode;
  uint16_t ec_port; char name[20];
 } __attribute__((packed)) cvp = { 2, MCA_TX_PORT, config.tx_topology, MCA_RX_PORT, config.rx_topology,
     0x1135e, 0x10f7c, 0xffff, {0} };
 mca_session.config = config;
 mca_session.output = route;
 mca_session.apr_port = mca_session_port(config.vsid);
 error = munch_call_apr(9, mca_session.apr_port, 0, 0x11378, NULL, 0, &reply);
 if (error) return error;
 /* Vendor strings are "2.1" through "2.4"; log only parsed version. */
 if (reply.bytes < 4 || reply.data[1] != '.' || reply.data[0] < '0' || reply.data[0] > '9' ||
     reply.data[2] < '0' || reply.data[2] > '9') return EPROTO;
 mca_session.cvd = (reply.data[0] - '0') * 10 + reply.data[2] - '0';
 MCA_LOG("cvd=%u cvp-api=%u vsid=0x%08x stage=%u\n", mca_session.cvd, config.cvp_version, config.vsid, config.stage);
 /* (q6voice.h: VOICEMMODE1_VSID_STR "11C05000" is what the vendor's passive create is given for VoiceMMode1) */
 if (config.vsid == 0x10c02000) memcpy(name, "default volte voice", 20);
 else if (config.vsid == 0x10c01000) memcpy(name, "default modem voice", 20);
 else snprintf(name, sizeof(name), "%08X", config.vsid);
 error = mca_create(9, 0x110ff, name, sizeof(name), &mca_session.mvm);
 if (error) return error;
 MCA_LOG("mvm passive rc=0 handle=%u\n", mca_session.mvm);
 error = mca_create(10, 0x11140, name, sizeof(name), &mca_session.cvs);
 if (error) return error;
 MCA_LOG("cvs passive rc=0 handle=%u\n", mca_session.cvs);
 error = mca_cmd(9, mca_session.mvm, 0x11327, &dual, sizeof(dual));
 if (error) return error;
 MCA_LOG("dual-control rc=0\n");
 if (config.stage < 3) {
  MCA_LOG("stage 2: passive sessions up, nothing routed or started (voice_audio=3 for the sound)\n");
  return 0;
 }
 /* Require a stereo mixer with bounded downlink gain before enabling either amplifier. */
 if (mca_session.cvd < 22 || config.cvp_version != 2) return ENOTSUP;
 /* Claim is set even on partial acquisition: release restores that partial path. */
 mca_session.route = true;
 error = munch_call_route_take();
 if (error) return error;
 error = mca_create(11, 0x13169, &cvp, sizeof(cvp), &mca_session.cvp);
 if (error) return error;
 MCA_LOG("cvp rc=0 handle=%u rx=0x%x tx=0x%x\n", mca_session.cvp, MCA_RX_PORT, MCA_TX_PORT);
 error = mca_formats(gain);
 if (error) return error;
 error = mca_cmd(11, mca_session.cvp, 0x100c6, NULL, 0);
 if (error) return error;
 error = mca_cmd(9, mca_session.mvm, 0x1123e, &mca_session.cvp, 2);
 if (error) return error;
 mca_session.attached = true;
 error = mca_set_volume(volume);
 if (error) return error;
 error = mca_set_mute(muted);
 if (error) return error;
 error = mca_cmd(9, mca_session.mvm, 0x11190, NULL, 0);
 /* A lost START reply must also be stopped before releasing the route. */
 mca_session.started = error == 0 || error == ETIMEDOUT || error == EPROTO;
 if (!error) MCA_LOG("START rc=0: the call's sound runs (mic=%u)\n", munch_call_route_mic() ? 1u : 0u);
 return error;
}
