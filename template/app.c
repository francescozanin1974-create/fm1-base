
/* Forest 1 - Dark/Forest FM Synth Engine on fm1-base */
#include "fastmath.h"

#define SET_MAGIC 0x46525331u            /* "FRS1": Forest 1 settings record */
#define SAMPLE_RATE 44100.0f
#define TWO_PI 6.28318530718f
#define DELAY_BUF_SIZE 16384             /* ~370ms stereo delay buffer */

typedef struct {
    uint32_t magic;
    int8_t octave;                       /* -2 .. +2 */
    uint8_t ble_off;                     /* Bluetooth off (REC held); 0 = on */
    uint8_t k[4];                        /* K1..K4 values (0..100) */
    uint8_t rsv[2];
} settings_t;

static settings_t set;
static uint8_t set_dirty;

static const char *const BTN_NAME[NB] = {"FX", "SEL", "ENV", "LFO", "EDIT", "GLO", "HOME", "SAVE", "ARP", "SEQ",
                                         "PLAY", "REC", "OCT-", "OCT+"};
static const char *const ENC_NAME[NE] = {"SELECT", "ALGO", "PRESET", "SQLCH", "CUTOFF", "CHAOS", "DELAY"};

/* ---------------------------------------------------------- Forest 1 DSP --- */
static volatile int32_t voice_note = -1;
static volatile float voice_vel = 1.0f;
static float voice_level, gain_now;

static struct {
    float phase[4];
    float lfo_phase;
    float sh_value;
    float filter_lp;
    float filter_bp;
    uint32_t rng_seed;
    float delay_buf[DELAY_BUF_SIZE];
    uint32_t delay_idx;
} dsp = { {0}, 0.0f, 0.0f, 0.0f, 0.0f, 0x1337BEEFu, {0}, 0 };

static inline float fast_random(void)
{
    dsp.rng_seed ^= dsp.rng_seed << 13;
    dsp.rng_seed ^= dsp.rng_seed >> 17;
    dsp.rng_seed ^= dsp.rng_seed << 5;
    return (float)(dsp.rng_seed & 0xFFFFu) / 32768.0f - 1.0f;
}

static void note_on(int32_t note, uint32_t vel)
{
    voice_vel = (float)vel / 127.0f;
    voice_note = note;
}

static void note_off(int32_t note)
{
    if (voice_note == note)
        voice_note = -1;
}

static volatile uint32_t midi_last, midi_last_port, midi_count;
static void midi_in(void)
{
    uint32_t pkt;
    int port;
    while (plat_midi_in(&pkt, &port)) {
        uint32_t st = (pkt >> 8) & 0xFFu, d1 = (pkt >> 16) & 0x7Fu, d2 = (pkt >> 24);
        if (st != 0xF8u && st != 0xFEu) {
            midi_last = pkt;
            midi_last_port = (uint32_t)port;
            midi_count++;
        }
        if ((st & 0xF0u) == 0x90u && d2)
            note_on((int32_t)d1, d2);
        else if ((st & 0xF0u) == 0x80u || (st & 0xF0u) == 0x90u)
            note_off((int32_t)d1);
    }
}

void app_render(int32_t *lr, uint32_t n, uint32_t master_q12)
{
    uint32_t i;
    int32_t note = voice_note;
    float target = note >= 0 ? 0.35f * voice_vel : 0.0f;
    float base_freq = note >= 0 ? 440.0f * fm_exp2f((float)(note - 69) / 12.0f) : 55.0f;
    float gain = (float)master_q12 / 4096.0f * 8300000.0f;

    /* Parametri mappati dai 4 encoder K1..K4 (0..100 -> range DSP) */
    float k0 = (float)set.k[0] * 0.01f;
    float k1 = (float)set.k[1] * 0.01f;
    float k2 = (float)set.k[2] * 0.01f;
    float k3 = (float)set.k[3] * 0.01f;

    float fm_squelch_index = k0 * 8.0f;
    float filter_cutoff    = 80.0f + (k1 * k1 * k1) * 11000.0f;
    float chaos_lfo_rate   = 0.5f + k2 * 34.5f;
    float delay_feedback   = k3 * 0.88f;

    float lfo_inc = chaos_lfo_rate / SAMPLE_RATE;
    float f_coeff = 2.0f * fm_sinf(3.14159265f * filter_cutoff / SAMPLE_RATE);
    if (f_coeff > 0.90f)
        f_coeff = 0.90f;

    midi_in();

    for (i = 0; i < n; i++) {
        float freq, phase_inc, op3, op2, carrier, sub, raw_signal, hp, filtered, dry, delayed, out_l, out_r;

        voice_level += (target - voice_level) * 0.002f;
        gain_now += (gain - gain_now) * 0.004f;

        /* 1. LFO Sample & Hold */
        dsp.lfo_phase += lfo_inc;
        if (dsp.lfo_phase >= 1.0f) {
            dsp.lfo_phase -= 1.0f;
            dsp.sh_value = fast_random();
        }

        freq = base_freq * (1.0f + dsp.sh_value * 0.08f);
        phase_inc = freq / SAMPLE_RATE;

        /* 2. Catena FM Dark/Forest (Op3 -> Op2 -> Op1 + Sub Op4) */
        dsp.phase[2] += phase_inc * 3.5f;
        if (dsp.phase[2] >= 1.0f) dsp.phase[2] -= 1.0f;
        op3 = fm_sinf(dsp.phase[2] * TWO_PI) * (fm_squelch_index * 1.5f);

        dsp.phase[1] += phase_inc;
        if (dsp.phase[1] >= 1.0f) dsp.phase[1] -= 1.0f;
        op2 = fm_sinf((dsp.phase[1] * TWO_PI) + op3) * fm_squelch_index;

        dsp.phase[0] += phase_inc;
        if (dsp.phase[0] >= 1.0f) dsp.phase[0] -= 1.0f;
        carrier = fm_sinf((dsp.phase[0] * TWO_PI) + op2);

        dsp.phase[3] += phase_inc * 0.5f;
        if (dsp.phase[3] >= 1.0f) dsp.phase[3] -= 1.0f;
        sub = fm_sinf(dsp.phase[3] * TWO_PI) * 0.4f;

        raw_signal = (carrier + sub) * 0.7f;

        /* 3. Filtro State-Variable risonante */
        dsp.filter_lp += f_coeff * dsp.filter_bp;
        hp = raw_signal - dsp.filter_lp - 0.22f * dsp.filter_bp;
        dsp.filter_bp += f_coeff * hp;

        filtered = (dsp.filter_lp * 0.4f) + (dsp.filter_bp * 0.6f);

        /* 4. Soft Clipping veloce (Pade approximation di tanh) */
        {
            float x = filtered * 1.8f;
            float x2 = x * x;
            float sat = x * (27.0f + x2) / (27.0f + 9.0f * x2);
            if (sat > 1.0f) sat = 1.0f;
            else if (sat < -1.0f) sat = -1.0f;
            dry = sat * voice_level;
        }

        /* 5. Delay Spaziale (K4) */
        delayed = dsp.delay_buf[dsp.delay_idx];
        dsp.delay_buf[dsp.delay_idx] = dry + delayed * delay_feedback;
        dsp.delay_idx = (dsp.delay_idx + 1u) % DELAY_BUF_SIZE;

        out_l = (dry + delayed * 0.55f) * gain_now;
        out_r = (dry + delayed * 0.75f) * gain_now;

        lr[2 * i]     = (int32_t)out_l;
        lr[2 * i + 1] = (int32_t)out_r;
    }
}

void app_panic(void)
{
    voice_note = -1;
    voice_level = 0.0f;
}

/* --------------------------------------------------------------- settings --- */
static void settings_defaults(void)
{
    set.magic = SET_MAGIC;
    set.octave = 0;
    set.ble_off = 0;
    set.k[0] = 45; /* Squelch default */
    set.k[1] = 55; /* Cutoff default */
    set.k[2] = 35; /* Chaos LFO default */
    set.k[3] = 60; /* Delay default */
}

static void settings_load(void)
{
    if (plat_store_load(OBJ_SETTINGS, &set, sizeof set) != (int)sizeof set || set.magic != SET_MAGIC
        || set.octave < -2 || set.octave > 2 || set.ble_off > 1u
        || set.k[0] > 100u || set.k[1] > 100u || set.k[2] > 100u || set.k[3] > 100u)
        settings_defaults();
}

void app_init(void) { settings_load(); }

/* --------------------------------------------------------------------- UI --- */
static struct {
    char msg[2][24];
    uint32_t msg_until;
    uint32_t keys, btn;
    uint8_t vel[NKEYS], prs[NKEYS];
    int32_t last_key;
    uint8_t looking;
    uint32_t rec_t;
    int32_t turns[NE];
    uint32_t turned_at[NE];
    uint8_t redraw;
} ui;

static void text_cat(char *d, const char *s)
{
    while (*d) d++;
    while (*s) *d++ = *s++;
    *d = 0;
}

static void int_text(int32_t v, char *b)
{
    char t[12];
    int n = 0;
    uint32_t u = (uint32_t)(v < 0 ? -v : v);
    do
        t[n++] = (char)('0' + u % 10u);
    while ((u /= 10u) && n < 11);
    if (v < 0) *b++ = '-';
    while (n) *b++ = t[--n];
    *b = 0;
}

void app_say(const char *a, const char *b)
{
    uint32_t i;
    char t[48];
    for (i = 0; i < 23u && a && a[i]; i++) ui.msg[0][i] = a[i];
    ui.msg[0][i] = 0;
    for (i = 0; i < 23u && b && b[i]; i++) ui.msg[1][i] = b[i];
    ui.msg[1][i] = 0;
    ui.msg_until = plat_ms() + 1300u;
    ui.redraw = 1;
    if (ann_on()) {
        t[0] = 0;
        text_cat(t, ui.msg[0]);
        if (ui.msg[1][0]) {
            text_cat(t, " ");
            text_cat(t, ui.msg[1]);
        }
        ann_say(t, 0, ANN_NOW);
    }
}

static void octave_text(char *t)
{
    t[0] = set.octave < 0 ? '-' : '+';
    t[1] = (char)('0' + (set.octave < 0 ? -set.octave : set.octave));
    t[2] = 0;
}

static void speak(void)
{
    ann_tick(plat_ms());
}

static void note_name(int32_t note, char *b)
{
    static const char *const N[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    char o[12];
    b[0] = 0;
    text_cat(b, N[note % 12]);
    int_text(note / 12 - 1, o);
    text_cat(b, o);
}

static void octave_step(int32_t d)
{
    int32_t o = clamp(set.octave + d, -2, 2);
    char t[4];
    if (o == set.octave) return;
    voice_note = -1;
    set.octave = (int8_t)o;
    set_dirty = 1;
    octave_text(t);
    app_say("OCTAVE", t);
}

int template_ble_off(void) { return set.ble_off; }

static void ble_toggle(void)
{
    set.ble_off = (uint8_t)!set.ble_off;
    set_dirty = 1;
    plat_ble_enable(!set.ble_off);
    app_say("BLUETOOTH", set.ble_off ? "OFF" : "ON");
}

static void ble_device_say(void)
{
    char name[21];
    if (btdev_found(btdev_pick(), name, 0))
        app_say("DEVICE", name);
    else
        app_say("BLE", "SCANNING");
}

static void ble_device_button(void)
{
    int ev;
    if (!btdev_busy() && !ui.looking) {
        ui.looking = 1;
        app_say("BLE", "SCANNING");
        return;
    }
    ev = btdev_save();
    ui.looking = 0;
    app_say(ev == BTDEV_CONNECTING ? btdev_word(ev) : "BLE", ev == BTDEV_CONNECTING ? btdev_name() : btdev_word(ev));
}

static void input(void)
{
    uint32_t keys, btn = plat_buttons(), k;
    int32_t e;
    touch_poll();
    keys = touch_keys();
    for (k = 0; k < NKEYS; k++) {
        uint32_t bit = 1u << k, v;
        int32_t note = 53 + (int32_t)k + 12 * set.octave;
        if ((keys & bit) && !(ui.keys & bit)) {
            v = touch_vel(k);
            ui.vel[k] = (uint8_t)v;
            ui.prs[k] = 0;
            ui.last_key = (int32_t)k;
            note_on(note, v);
            plat_midi_send(0x09u | 0x90u << 8 | (uint32_t)note << 16 | v << 24, TO_USB | TO_BLE);
        } else if (!(keys & bit) && (ui.keys & bit)) {
            ui.prs[k] = 0;
            note_off(note);
            plat_midi_send(0x08u | 0x80u << 8 | (uint32_t)note << 16, TO_USB | TO_BLE);} else if ((keys & bit) && touch_pressure(k) != ui.prs[k]) {
ui.prs[k] = touch_pressure(k);
ui.redraw = 1;
plat_midi_send(0x0Au | 0xA0u << 8 | (uint32_t)note << 16 | (uint32_t)ui.prs[k] << 24, TO_USB | TO_BLE);
}
}
for (k = 0; k < NB; k++) {
uint32_t bit = 1u << k;
if (!(btn & bit) || (ui.btn & bit)) continue;
if (k == B_OCTDN)
octave_step(-1);
else if (k == B_OCTUP)
octave_step(1);
else if (k == B_REC && FM1B_BLE)
ui.rec_t = plat_ms();
else if (k == B_SAVE) {
if (plat_store_save(OBJ_SETTINGS, &set, sizeof set) == 0) {
set_dirty = 0;
app_say("SAVED", "");
} else {
app_say("SAVE", "FAILED");
}
} else {
app_say("BUTTON", BTN_NAME[k]);
}
}
if (FM1B_BLE && ui.rec_t) {
if (btn >> B_REC & 1u) {
if (plat_ms() - ui.rec_t >= 1000u) {
ui.rec_t = 0;
ble_toggle();
}
} else {
ui.rec_t = 0;
if (FM1B_BLE_CENTRAL && !set.ble_off)
ble_device_button();
else
app_say("BUTTON", "REC");
}
}
for (k = 0; k < NE; k++) {
char t[12];
if ((e = plat_enc((int)k)) == 0) continue;
ui.turns[k] += e;
ui.turned_at[k] = plat_ms();
ui.redraw = 1;
if (k == EN_ALGO && FM1B_BLE_CENTRAL && ui.looking) {
btdev_choose(btdev_pick() + e);
ble_device_say();
} else if (k >= EN_K1 && k <= EN_K4) {
uint32_t idx = k - EN_K1;
int32_t val = clamp((int32_t)set.k[idx] + e * 3, 0, 100);
set.k[idx] = (uint8_t)val;
set_dirty = 1;
int_text(val, t);
app_say(ENC_NAME[k], t);
} else {
int_text(ui.turns[k], t);
app_say(ENC_NAME[k], t);
}
}
if (keys != ui.keys || btn != ui.btn) ui.redraw = 1;
ui.keys = keys;
ui.btn = btn;
plat_glow(1);
plat_leds(btn | (set_dirty ? 1u << B_SAVE : 0u), keys);
}
void app_input_only(void) { input(); }
static void cell(int32_t x, int32_t y, int32_t w, const char *s, int on)
{
cv_rect(x, y, w, 18, on ? C_HI : C_LINE);
cv_text(x + (w - text_w(&FONT_XS, s)) / 2, y + 2, &FONT_XS, s, on ? C_BLACK : C_GRAY);
}
static void key_cell(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t k, uint16_t off)
{
int32_t v, p;
cv_rect(x, y, w, h, off);
if (!(ui.keys >> k & 1u)) return;
v = (ui.vel[k] * h + 126) / 127;
p = (ui.prs[k] * h + 126) / 127;
cv_rect(x, y + h - v, w, v, C_HI);
if (p) cv_rect(x + 2, y + h - p, w - 4, p, C_WHITE);
}
static void draw(void)
{
char t[24];
int32_t note = voice_note;
uint32_t i, now = plat_ms(), pct = plat_master() * 100u / 4096u;
static const uint8_t WK[16] = PLAT_WHITE_KEYS, BK[11] = PLAT_BLACK_KEYS;
cv_begin(240, 32, C_BLACK);
if (now < ui.msg_until) {
int32_t x = cv_text(10, 6, &FONT_B, ui.msg[0], C_WHITE);
cv_text(x + 8, 6, &FONT_B, ui.msg[1], C_HI);
} else {
int32_t x = cv_text(10, 6, &FONT_B, "FOREST 1", C_WHITE);
if (FM1B_BLE)
x = cv_text(x + 8, 10, &FONT_XS, "BLE", plat_ble_connected() ? C_HI : C_DIM);
if (FM1B_BLE_CENTRAL)
cv_text(x + 6, 10, &FONT_XS, "DEV", plat_ble_device() == BLE_DEV_READY ? C_HI : C_DIM);
if (note >= 0) {
int32_t nx;
note_name(note, t);
nx = 230 - text_w(&FONT_B, t);
cv_text(nx, 6, &FONT_B, t, C_HI);
}
}
cv_blit(0, 0);
cv_begin(240, 144, C_BLACK);
for (i = 0; i < NB; i++)
cell(4 + (int32_t)(i % 4u) * 58, (int32_t)(i / 4u) * 21, 56, BTN_NAME[i], (ui.btn >> i) & 1u);
for (i = 0; i < NE; i++) {
int32_t x = 4 + (int32_t)(i % 4u) * 58, y = 88 + (int32_t)(i / 4u) * 28;
int lit = ui.turned_at[i] && now - ui.turned_at[i] < 300u;
cv_text(x, y, &FONT_XS, ENC_NAME[i], lit ? C_HI : C_GRAY);
int32_t disp = (i >= EN_K1 && i <= EN_K4) ? (int32_t)set.k[i - EN_K1] : ui.turns[i];
int_text(disp, t);
cv_text(x, y + 13, &FONT_XS, t, lit ? C_WHITE : C_DIM);
}
cv_blit(0, 36);
cv_begin(240, 60, C_BLACK);
for (i = 0; i < 16u; i++)
key_cell(4 + (int32_t)i * 14, 14, 13, 14, WK[i], C_DIM);
for (i = 0; i < 11u; i++) {
static const uint8_t AT[11] = {0, 1, 2, 4, 5, 7, 8, 9, 11, 12, 14};
key_cell(4 + (int32_t)AT[i] * 14 + 8, 0, 11, 12, BK[i], C_LINE);
}
octave_text(t);
cv_text(4, 36, &FONT_XS, "OCT", C_GRAY);
cv_text(30, 36, &FONT_XS, t, C_WHITE);
int_text((int32_t)pct, t);
text_cat(t, "%");
cv_text(180, 36, &FONT_XS, "VOL", C_GRAY);
cv_text(206, 36, &FONT_XS, t, C_WHITE);
cv_blit(0, 180);
}
void app_tick(void)
{
    uint32_t now = plat_ms();
    static uint32_t last_draw;
    input();
    speak();
    if (ui.redraw || now - last_draw >= 40u) {
        ui.redraw = 0;
        last_draw = now;
        draw();
    }
}

int app_file_busy(void) { return 0; }
void app_ui_init(void) { ui.redraw = 1; }
void app_frame(void) { app_tick(); }
void app_file_changed(uint32_t obj) { if (obj == OBJ_SETTINGS) settings_load(); ui.redraw = 1; }
