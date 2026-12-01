/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MT6628_BT_H4_H
#define MT6628_BT_H4_H

/* H4 stream parser shared with the host tests. No STP boundary assumptions.
 * Event / ACL / SCO only: MT6628 has no ISO support. Caller serializes access.
 * A malformed stream stays failed until close/open, avoiding false packets. */
struct mt6628_h4 {
	unsigned char data[4096];
	unsigned int used, need, header;
	int failed;
};

static inline int mt6628_h4_byte(struct mt6628_h4 *s, unsigned char byte)
{
	unsigned int payload;

	if (s->failed)
		return -1;
	if (!s->used) {
		s->header = byte == 4 ? 3 : byte == 2 ? 5 : byte == 3 ? 4 : 0;
		if (!s->header)
			goto bad;
		s->need = s->header;
	}
	s->data[s->used++] = byte;
	if (s->used == s->header) {
		payload = s->data[0] == 2 ? s->data[3] | (s->data[4] << 8) :
			s->data[s->header - 1];
		s->need += payload;
		if (s->need > sizeof(s->data))
			goto bad;
	}
	if (s->used == s->need) {
		s->used = 0;
		return 1;
	}
	return 0;
bad:
	s->failed = 1;
	return -1;
}
#endif
