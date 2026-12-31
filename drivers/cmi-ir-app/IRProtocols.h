#ifndef IR_PROTOCOLS_H
#define IR_PROTOCOLS_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    IR_CAT_AC   = 0,
    IR_CAT_TV   = 1,
    IR_CAT_BOX  = 2,
    IR_CAT_FAN  = 3,
} IRCategory;

typedef enum {
    /* AC protocols */
    IR_PROTO_TCL_DUAL = 1,
    IR_PROTO_TCL_TAC,
    IR_PROTO_TCL_GZ,
    IR_PROTO_TCL_96,
    IR_PROTO_GREE_YAW1F,
    IR_PROTO_GREE_YBOFB,
    IR_PROTO_GREE_YAN1F1,
    IR_PROTO_MIDEA_COOLIX,
    IR_PROTO_MIDEA_R05D,
    IR_PROTO_HAIER_YRW02,
    IR_PROTO_HAIER_HS057,
    IR_PROTO_AUX_104,
    IR_PROTO_KELON_48,
    IR_PROTO_KELON_168,
    IR_PROTO_DAIKIN_280,
    IR_PROTO_DAIKIN_160,
    IR_PROTO_MITSU_144,
    IR_PROTO_MITSU_HEAVY88,
    IR_PROTO_PANASONIC_AC,
    IR_PROTO_CHIGO_96,
    IR_PROTO_SAMSUNG_AC,
    IR_PROTO_LG_AC,
    IR_PROTO_SHARP_AC,
    IR_PROTO_TOSHIBA_AC,
    /* Key-based protocols (TV / Box / Fan) */
    IR_PROTO_NEC,
    IR_PROTO_NEC_EXT,
    IR_PROTO_SONY12,
    IR_PROTO_SONY15,
    IR_PROTO_SAMSUNG32,
    IR_PROTO_RC5,
    IR_PROTO_PANASONIC_TV,
    IR_PROTO_SHARP15,
} IRProtoType;

typedef enum {
    IR_KEY_POWER = 0,
    IR_KEY_MUTE,
    IR_KEY_SOURCE,
    IR_KEY_VOL_UP,
    IR_KEY_VOL_DOWN,
    IR_KEY_CH_UP,
    IR_KEY_CH_DOWN,
    IR_KEY_UP,
    IR_KEY_DOWN,
    IR_KEY_LEFT,
    IR_KEY_RIGHT,
    IR_KEY_OK,
    IR_KEY_BACK,
    IR_KEY_HOME,
    IR_KEY_MENU,
    IR_KEY_FAN_SPEED,
    IR_KEY_FAN_SWING,
    IR_KEY_FAN_MODE,
    IR_KEY_FAN_TIMER,
    IR_KEY_MAX
} IRKeyCode;

typedef struct {
    int power;     /* 0=off, 1=on */
    int mode;      /* 0=auto, 1=cool, 2=dry, 3=fan, 4=heat */
    int temp;      /* 16..30 */
    int fan;       /* 0=auto, 1=low, 2=mid, 3=high */
    int swing;     /* 0=off, 1=on */
} IRACState;

typedef struct {
    const char *scheme_id;
    const char *label;
    IRProtoType proto;
    uint32_t    freq_hz;
    uint32_t    addr;          /* for NEC/Sony/Samsung/RC5/Panasonic */
    uint16_t    keys[IR_KEY_MAX]; /* 0xFFFF = unmapped */
} IRScheme;

typedef struct {
    const char *brand_id;
    const char *name;
    const char *search_tags;
    IRCategory  category;
    const IRScheme *schemes;
    size_t      scheme_count;
} IRBrand;

/* Catalog access */
const IRBrand *ir_get_brands(size_t *out_count);
const IRScheme *ir_find_scheme(const char *brand_id, const char *scheme_id, const IRBrand **out_brand);

/* Pulse generation & transmission */
size_t ir_encode_ac(const IRScheme *scheme, const IRACState *st, uint32_t *out, size_t max_out);
size_t ir_encode_key(const IRScheme *scheme, IRKeyCode key, uint32_t *out, size_t max_out);
size_t ir_encode_nec_raw(uint8_t addr, uint8_t cmd, uint32_t *out);
int    ir_transmit(uint32_t freq_hz, uint32_t duty_pct, const uint32_t *pulses, size_t count, int *out_err);

#endif
