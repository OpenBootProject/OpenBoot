// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* obwlan core against the byte examples of WIFI-PROTOCOL-SPEC.md (2.6 the passive scan request, 1.2 the context info, 1.4 the open messages) */
#include "../../win/network/obwlan-n1/core/obwlan_core.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    static const u8 want[0x40] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x40, 0, 0x34, 0x12, 0x0f, 0, 1, 0,
                                  1, 0, 0, 0x80, 0, 0, 0, 0x12, 0x28, 0, 0x28, 0, 0x6e, 0,
                                  4, 1, 0x0d, 0, 3, 1, 0, 0, 0, 6, 0, 0, 0, 0x0b, 0, 0, 0, 0x65, 1, 5, 0, 0, 0, 1, 0, 0};
    static const u8 ch[3][2] = {{1, 0}, {6, 0}, {11, 0}};
    u8 body[0x100], m[0x800], c[0x68], o[0x40];
    u32 bl = obw_scan_body(body, 1, 1, ch, 3), n = obw_aci_req(m, 0x1000f, 0x1234, body, bl);
    struct obw_cd cd;
    static const u8 e[16] = {0, 0x04, 2, 0, 7, 0, 0xa8, 0, 0, 1, 0, 0, 0x78, 0x56, 0x34, 0x12};

    assert(n == 0x40 && !memcmp(m, want, 0x40));
    obw_ctx(c, 0x8f0000000ull);
    assert(obw_g16(c) == 0x300 && obw_g16(c + 2) == 0x68 && obw_g32(c + 0x08) == 0xf0000068u && obw_g32(c + 0x0c) == 8 && obw_g16(c + 0x30) == 234 &&
           obw_g16(c + 0x32) == 192 && obw_g32(c + 0x34) == 0xf0000720u && obw_g32(c + 0x3c) == 0xf0000820u && obw_g16(c + 0x44) == 16 && obw_g16(c + 0x4a) == 0xffff &&
           obw_g32(c + 0x58) == 0xf0100000u && obw_g32(c + 0x60) == 0x500000 && c[0x50] == 0 && obw_g16(c + 0x54) == 0);
    assert(OBW_IDX_TR_TAIL == OBW_IDX_CR_HEAD + 2 * OBW_NCR && OBW_IDX_CR_TAIL == OBW_IDX_TR_TAIL + 2 * OBW_NTR && OBW_IDX_TR_HEAD == OBW_IDX_CR_TAIL + 2 * OBW_NCR &&
           OBW_MCR == OBW_IDX_TR_HEAD + 2 * OBW_NTR && OBW_MGT_BUF + 31 * OBW_MGT_SZ <= OBW_SCRATCH && obw_tr_off(4) + 0x200 <= OBW_CMD_BUF);
    obw_cr_open(o, 3, 0x100002400ull, 32);
    assert(o[0] == 2 && obw_g16(o + 4) == 3 && obw_g16(o + 6) == 3 && obw_g32(o + 8) == 0x2400 && obw_g32(o + 12) == 1 && obw_g16(o + 0x10) == 32 &&
           obw_g16(o + 0x12) == 0xffff && obw_g16(o + 0x14) == 0xffff && obw_g16(o + 0x1c) == 2);
    obw_tr_open(o, 3, 0x2c00, 32);
    assert(o[0] == 1 && obw_g16(o + 4) == 3 && obw_g32(o + 0x10) == 0xffffffffu && obw_g16(o + 0x18) == 32 && obw_g16(o + 0x1a) == 3 && obw_g16(o + 0x1c) == 0 &&
           obw_g16(o + 0x1e) == 0 && obw_g16(o + 0x24) == 2);
    obw_cd(e, &cd);
    assert(cd.status == 4 && obw_cd_ok(&cd) && cd.ring == 2 && cd.tag == 7 && cd.len == 0xa8 && cd.word == 0x12345678u);
    {
        u8 g[0x80] = {0x71, 0x18};
        const u8 *f, *rt, *s;
        u32 rl, fl;

        obw_p16(g + 0x10, 0x18 + 8 + 0x24 + 5);
        g[0x18 + 2] = 8;
        g[0x18 + 8 + 0x24] = 0;
        g[0x18 + 8 + 0x25] = 3;
        memcpy(g + 0x18 + 8 + 0x26, "net", 3);
        fl = obw_mgmt_frame(g, sizeof g, &f, &rt, &rl);
        assert(fl == 0x29 && rl == 8 && f == g + 0x20 && obw_ssid(f, fl, &s) == 3 && !memcmp(s, "net", 3));
        obw_p16(g + 0x10, 0x200);
        assert(!obw_mgmt_frame(g, sizeof g, &f, &rt, &rl));
    }
    { /* stage 2, against the bytes of run wifi1-c1 */
        /* the radiotap header of the first beacon (log L053): 2462 MHz, -48 dBm */
        static const u8 rt[36] = {0x00, 0x00, 0x60, 0x00, 0x6f, 0x00, 0x40, 0x40, 0x68, 0xf9, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
                                  0x9e, 0x09, 0x80, 0x00, 0xd0, 0xa2, 0xfa, 0x56, 0x1d, 0xc8, 0x00, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x03, 0x02};
        u8 full[0x60] = {0}, rsp[0x40] = {0x41, 0x18}, hw[8][2], sc[OBW_CH_MAX][2], fr[64] = {0x80}, tlv[128], req[64], *q;
        u32 freq = 0, chan = 0, band = 9, n2, o2 = 0, ty, vl;
        const u8 *v;
        int dbm = 0;

        memcpy(full, rt, sizeof rt);
        assert(obw_radiotap(full, sizeof full, &freq, &dbm) == 3 && freq == 2462 && dbm == -48);
        assert(obw_radiotap(full, 7, &freq, &dbm) == 0 && obw_radiotap(full, 0x5f, &freq, &dbm) == 0);
        assert(obw_freq_chan(2462, &chan, &band) && chan == 11 && band == 0 && obw_freq_chan(5180, &chan, &band) && chan == 36 && band == 1 &&
               obw_freq_chan(5955, &chan, &band) && chan == 1 && band == 2 && obw_freq_chan(2484, &chan, &band) && chan == 14 && !obw_freq_chan(3000, &chan, &band));
        assert(obw_chan_freq(11, 0) == 2462 && obw_chan_freq(165, 1) == 5825 && obw_chan_freq(5, 2) == 5975 && obw_chan_freq(14, 0) == 2484);
        assert(obw_quality(-48) == 100 && obw_quality(-75) == 50 && obw_quality(-120) == 0);
        /* the channel list (log L035..): entries {12, 0x10, 0, 0} passive 2.4 GHz, {36, 1, 0, 0}, {52, 0x51, 0, 0} DFS, {38, 5, 2, 0} 40 MHz (left out) */
        {
            static const u8 ent[5][4] = {{1, 0, 0, 0}, {12, 0x10, 0, 0}, {36, 1, 0, 0}, {52, 0x51, 0, 0}, {38, 5, 2, 0}};

            rsp[0x18] = 5;
            memcpy(rsp + 0x19, ent, sizeof ent);
        }
        n2 = obw_hw_channels(rsp, 0x19 + 20, hw, 8);
        assert(n2 == 4 && hw[1][0] == 12 && hw[1][1] == 0 && hw[3][0] == 52 && hw[3][1] == 1);
        assert(obw_hw_channels(rsp, 0x19 + 7, hw, 8) == 1 && obw_hw_channels(rsp, 0x18, hw, 8) == 0);
        /* a WDI scan request naming 2.4 GHz {1, 6} and 5 GHz {52}: 6 is not in the hardware list */
        q = obw_tlv(req, OBW_TLV_BAND_CHANNEL, 8 + 12);
        q = obw_tlv(q, OBW_TLV_BANDID, 4);
        obw_p32(q, 1);
        q = obw_tlv(q + 4, OBW_TLV_CHANNEL_LIST, 8);
        obw_p32(q, 1);
        obw_p32(q + 4, 6);
        q = obw_tlv(q + 8, OBW_TLV_BAND_CHANNEL, 8 + 8);
        q = obw_tlv(q, OBW_TLV_BANDID, 4);
        obw_p32(q, 2);
        q = obw_tlv(q + 4, OBW_TLV_CHANNEL_LIST, 4);
        obw_p32(q, 52);
        n2 = obw_scan_channels(req, (u32)(q + 4 - req), (const u8 (*)[2])hw, 4, sc);
        assert(n2 == 2 && sc[0][0] == 1 && sc[0][1] == 0 && sc[1][0] == 52 && sc[1][1] == 1);
        assert(obw_scan_channels(req, 0, (const u8 (*)[2])hw, 4, sc) == 4 && obw_scan_channels(req, 3, (const u8 (*)[2])hw, 4, sc) == 4);
        /* a BSS entry: 24-byte header + 12 fixed bytes + an SSID element */
        memcpy(fr + 0x10, "\x74\xfa\x29\x47\x51\xae", 6);
        fr[36] = 0;
        fr[37] = 2;
        fr[38] = 'o';
        fr[39] = 'b';
        n2 = obw_bss_entry(tlv, sizeof tlv, fr, 40, -48, 11, 0);
        assert(n2 == 4 + 10 + 4 + 16 + 12 + 12 && obw_g16(tlv) == 0x08 && obw_g16(tlv + 2) == n2 - 4);
        assert(obw_tlv_next(tlv + 4, n2 - 4, &o2, &ty, &v, &vl) && ty == 0x02 && vl == 6 && !memcmp(v, fr + 0x10, 6));
        assert(obw_tlv_next(tlv + 4, n2 - 4, &o2, &ty, &v, &vl) && ty == 0x0a && vl == 16 && v[14] == 'o');
        assert(obw_tlv_next(tlv + 4, n2 - 4, &o2, &ty, &v, &vl) && ty == 0x0b && vl == 8 && obw_g32(v) == 0xffffffd0u && obw_g32(v + 4) == 100);
        assert(obw_tlv_next(tlv + 4, n2 - 4, &o2, &ty, &v, &vl) && ty == 0x3a && obw_g32(v) == 11 && obw_g32(v + 4) == 1);
        assert(!obw_tlv_next(tlv + 4, n2 - 4, &o2, &ty, &v, &vl));
        fr[0] = 0x50;
        assert(obw_bss_entry(tlv, sizeof tlv, fr, 40, -48, 36, 1) && obw_g16(tlv + 14) == 0x09 && obw_bss_entry(tlv, 40, fr, 40, 0, 1, 0) == 0 &&
               obw_bss_entry(tlv, sizeof tlv, fr, 35, 0, 1, 0) == 0);
    }
    puts("obwlan_host: ALL PASS");
        { /* access category of a frame: 802.1p user priority -> AC, the ring's TID, DSCP precedence of IPv4 / IPv6 */
        static const u8 want_ac[8] = {0, 1, 1, 0, 2, 2, 3, 3};
        u8 v4[34] = {0}, v6[54] = {0};
        u32 k;

        for (k = 0; k < 8; k++)
            assert(obw_up_ac(k) == want_ac[k]);
        assert(obw_ac_tid(0) == 0 && obw_ac_tid(1) == 2 && obw_ac_tid(2) == 4 && obw_ac_tid(3) == 6);
        v4[12] = 0x08;
        v4[14] = 0x45;
        v4[15] = 0xb8; /* DSCP 46 (EF) */
        assert(obw_eth_up(v4, sizeof v4) == 5 && obw_up_ac(obw_eth_up(v4, sizeof v4)) == 2);
        v4[15] = 0x20; /* DSCP 8 (CS1) */
        assert(obw_eth_up(v4, sizeof v4) == 1 && obw_up_ac(1) == 1);
        v4[15] = 0;
        assert(obw_eth_up(v4, sizeof v4) == 0 && obw_eth_up(v4, 15) == 0);
        v6[12] = 0x86;
        v6[13] = 0xdd;
        v6[14] = 0x6c; /* traffic class 0xc0 (CS6): version 6, class high nibble 0xc */
        v6[15] = 0x00;
        assert(obw_eth_up(v6, sizeof v6) == 6 && obw_up_ac(6) == 3);
        v6[12] = 0x08;
        v6[13] = 0x06; /* ARP */
        assert(obw_eth_up(v6, sizeof v6) == 0);
        assert(OBW_DTX_BUF + OBW_DTX_BUFS * OBW_DATA_SZ <= OBW_DTX_TR && OBW_DTX_TR + OBW_DTX_RINGS * OBW_DTX_N * 32u <= OBW_TOTAL && OBW_DRX_BUF + OBW_DRX_N * OBW_DATA_SZ <= OBW_DTX_BUF &&
               OBW_DTX_CR + OBW_DTX_CRN * 32u <= OBW_DRX_BUF && !(OBW_DTX_N & (OBW_DTX_N - 1)) && OBW_DRX_CR + OBW_DRX_N * 32u <= OBW_DRX_TR &&
               OBW_DRX_TR + OBW_DRX_N * 16u <= OBW_DTX_CR && !(OBW_DRX_N & (OBW_DRX_N - 1)) && OBW_SCRATCH + OBW_SCRATCH_SZ <= OBW_DRX_CR);
    }
    { /* the preferred band: which of Windows' candidates is joined, and the scan's channel order */
        static const struct obw_cand c[5] = {{{1, 0, 0, 0, 0, 1}, 1, -33}, {{1, 0, 0, 0, 0, 2}, 2, -45}, {{1, 0, 0, 0, 0, 3}, 2, -32}, {{1, 0, 0, 0, 0, 4}, 0, -30},
                                             {{1, 0, 0, 0, 0, 5}, 2, -80}};
        static const struct obw_cand weak[2] = {{{2, 0, 0, 0, 0, 1}, 1, -40}, {{2, 0, 0, 0, 0, 2}, 2, -73}};
        static const struct obw_cand zero[2] = {{{3, 0, 0, 0, 0, 1}, 1, -40}, {{3, 0, 0, 0, 0, 2}, 2, 0}};
        u8 ch[6][2] = {{1, 0}, {36, 1}, {5, 2}, {6, 0}, {37, 2}, {40, 1}};

        assert(obw_pref_band(OBW_PREF_NONE) == 0xff && obw_pref_band(OBW_PREF_24) == 0 && obw_pref_band(OBW_PREF_5) == 1 && obw_pref_band(OBW_PREF_6) == 2 && obw_pref_band(4) == 0xff);
        static struct obw_fail t[OBW_FAIL_N]; /* nothing refused yet */
        u32 k;

        assert(obw_pick_cand(c, 5, OBW_PREF_NONE, t, 0) == 0 && obw_pick_cand(c, 5, 7, t, 0) == 0);
        assert(obw_pick_cand(c, 5, OBW_PREF_6, t, 0) == 2);         /* the strongest 6 GHz one, not Windows' first and not the first 6 GHz one */
        assert(obw_pick_cand(c, 5, OBW_PREF_24, t, 0) == 3 && obw_pick_cand(c, 5, OBW_PREF_5, t, 0) == 0 && obw_pick_cand(c, 3, OBW_PREF_24, t, 0) == 0);
        assert(obw_pick_cand(weak, 2, OBW_PREF_6, t, 0) == 0);      /* too weak to be preferred */
        assert(obw_pick_cand(zero, 2, OBW_PREF_6, t, 0) == 0);      /* a signal of 0 is "not known" */
        assert(obw_pick_cand(c, 0, OBW_PREF_6, t, 0) == 0);
        obw_fail_note(t, c[2].bssid, 100);
        assert(obw_fail_is(t, c[2].bssid, 99) && !obw_fail_is(t, c[2].bssid, 100) && !obw_fail_is(t, c[1].bssid, 0));
        assert(obw_pick_cand(c, 5, OBW_PREF_6, t, 50) == 1 && obw_pick_cand(c, 5, OBW_PREF_6, t, 100) == 2); /* the next 6 GHz one, until the time is over */
        obw_fail_note(t, c[1].bssid, 200);
        assert(obw_pick_cand(c, 5, OBW_PREF_6, t, 50) == 0);        /* both strong 6 GHz ones refused: Windows' first, on another band */
        obw_fail_note(t, c[0].bssid, 200);
        assert(obw_pick_cand(c, 5, OBW_PREF_6, t, 50) == 3);        /* Windows' first refused too: its next that did not */
        obw_fail_note(t, c[3].bssid, 200);
        obw_fail_note(t, c[4].bssid, 200);
        assert(obw_pick_cand(c, 5, OBW_PREF_6, t, 50) == 0);        /* all refused: Windows' first */
        obw_fail_clear(t, c[2].bssid);
        assert(!obw_fail_is(t, c[2].bssid, 50) && obw_pick_cand(c, 5, OBW_PREF_6, t, 50) == 2);
        memset(t, 0, sizeof t);
        for (k = 0; k < OBW_FAIL_N + 1; k++) { /* a full table loses the entry that ends first; one address has one entry */
            u8 a[6] = {9, 0, 0, 0, 0, (u8)k};

            obw_fail_note(t, a, 1000 + k);
            obw_fail_note(t, a, 1000 + k);
            assert(obw_fail_is(t, a, 500));
        }
        for (k = 0; k < OBW_FAIL_N + 1; k++) {
            u8 a[6] = {9, 0, 0, 0, 0, (u8)k};

            assert(obw_fail_is(t, a, 500) == (k != 0));
        }
        memset(t, 0, sizeof t);
        { /* the lists of 2026-12-22 (addresses replaced): both 6 GHz BSSs refuse. Without a preference the task goes to 5 GHz next, not to the other 6 GHz one */
            static const struct obw_cand d[6] = {{{5, 0, 0, 0, 0, 1}, 1, -44}, {{5, 0, 0, 0, 0, 2}, 2, -34}, {{5, 0, 0, 0, 0, 3}, 0, -50}, {{5, 0, 0, 0, 0, 4}, 2, -61},
                                                 {{5, 0, 0, 0, 0, 5}, 0, -54}, {{5, 0, 0, 0, 0, 6}, 1, -68}};
            u32 tried = 0, bands = 0, at = obw_pick_cand(d, 6, OBW_PREF_6, t, 0);

            assert(at == 1);
            tried = 1u << 1;
            bands = 1u << 2;
            assert(obw_next_cand(d, 6, 0, tried, bands, t, 0) == 0); /* 5 GHz, -44 */
            assert(obw_next_cand(d, 6, OBW_PREF_6, tried, bands, t, 0) == 3); /* 6 GHz preferred: the other one first, then as without */
            assert(obw_next_cand(d, 6, OBW_PREF_6, tried | 1u << 3, bands, t, 0) == 0);
            tried |= 1u << 0;
            bands |= 1u << 1;
            assert(obw_next_cand(d, 6, 0, tried, bands, t, 0) == 2); /* 2.4 GHz, -50: the last band not tried */
            tried |= 1u << 2;
            bands |= 1u << 0;
            assert(obw_next_cand(d, 6, 0, tried, bands, t, 0) == 4); /* every band failed: the strongest one left */
            obw_fail_note(t, d[4].bssid, 100);
            assert(obw_next_cand(d, 6, 0, tried, bands, t, 0) == 3); /* it refused a moment ago: after the others */
            tried |= 1u << 3 | 1u << 5;
            assert(obw_next_cand(d, 6, 0, tried, bands, t, 0) == 4);
            assert(obw_next_cand(d, 6, 0, 0x3f, bands, t, 0) == 6 && obw_next_cand(d, 0, OBW_PREF_5, 0, 0, t, 0) == 0); /* none left */
            assert(obw_next_cand(weak, 2, 0, 1, 2, t, 0) == 1 && obw_next_cand(zero, 2, 0, 1, 2, t, 0) == 1); /* weak or unknown signals are still tried, at the end */
        }
        memset(t, 0, sizeof t);
        { /* the list of 2026-12-23 21:17Z (addresses replaced), 5 GHz preferred: the near access point declines every join on 5 and 6 GHz, the far one takes us on 5 GHz. A weak one of the
           * preferred band is still no better than a usable one of another band */
            static const struct obw_cand d[6] = {{{6, 0, 0, 0, 0, 1}, 1, -35}, {{6, 0, 0, 0, 0, 2}, 2, -36}, {{6, 0, 0, 0, 0, 3}, 2, -52}, {{6, 0, 0, 0, 0, 4}, 1, -58},
                                                 {{6, 0, 0, 0, 0, 5}, 0, -37}, {{6, 0, 0, 0, 0, 6}, 0, -54}};
            struct obw_cand w[6];

            assert(obw_pick_cand(d, 6, OBW_PREF_5, t, 0) == 0 && obw_next_cand(d, 6, OBW_PREF_5, 1, 2, t, 0) == 3);
            assert(obw_next_cand(d, 6, OBW_PREF_5, 1 | 8, 2, t, 0) == 1); /* both of 5 GHz tried: the strongest of the other bands */
            memcpy(w, d, sizeof w);
            w[3].rssi = -80;
            assert(obw_next_cand(w, 6, OBW_PREF_5, 1, 2, t, 0) == 1);
            obw_fail_note(t, d[3].bssid, 100); /* it refused a moment ago: after those that did not */
            assert(obw_next_cand(d, 6, OBW_PREF_5, 1, 2, t, 0) == 1);
        }
        /* seen on 2026-12-22: 137 (the access point's status 37), 308 (association timeout), 1 (unspecified). Not with a wrong key: 15 / 316 / 362 / 365 / 386 */
        assert(obw_join_retry(137) && obw_join_retry(308) && obw_join_retry(1) && obw_join_retry(130) && obw_join_retry(306) && obw_join_retry(0));
        assert(!obw_join_retry(15) && !obw_join_retry(2) && !obw_join_retry(115) && !obw_join_retry(316) && !obw_join_retry(362) && !obw_join_retry(365) && !obw_join_retry(386));
        obw_scan_order(ch, 6, OBW_PREF_6);
        assert(ch[0][0] == 5 && ch[0][1] == 2 && ch[1][0] == 37 && ch[1][1] == 2 && ch[2][0] == 1 && ch[3][0] == 36 && ch[4][0] == 6 && ch[5][0] == 40 && ch[5][1] == 1);
        obw_scan_order(ch, 6, OBW_PREF_NONE);
        assert(ch[0][0] == 5 && ch[2][0] == 1 && ch[5][0] == 40);
        obw_scan_order(ch, 6, OBW_PREF_5);
        assert(ch[0][0] == 36 && ch[1][0] == 40 && ch[2][0] == 5 && ch[3][0] == 37 && ch[4][0] == 1 && ch[5][0] == 6);
        obw_scan_order(ch, 0, OBW_PREF_5);
    }
    { /* a parked transport: taken over only when its record agrees with the index arrays of its buffer */
        static u8 buf[OBW_TOTAL];
        struct obw_keep *k = (struct obw_keep *)(buf + OBW_KEEP);
        u32 i;

        assert(sizeof(struct obw_keep) <= OBW_KEEP_SZ && OBW_DTX_TR + OBW_DTX_RINGS * OBW_DTX_N * 32u <= OBW_KEEP && !(OBW_KEEP & 0xfffu) && !(OBW_TOTAL & 0xfffu));
        assert(obw_keep_check(k, buf) == 1); /* no record */
        k->magic = OBW_KEEP_MAGIC;
        k->ver = OBW_KEEP_VER;
        k->total = OBW_TOTAL;
        k->state = OBW_KEEP_LIVE;
        assert(obw_keep_check(k, buf) == 2); /* an instance that went away without parking */
        k->state = OBW_KEEP_PARKED;
        k->mtrHead = 9;
        k->mcrTail = 9;
        k->rqHead = 30;
        k->rqCrTail = 29;
        for (i = 0; i < 3; i++) {
            k->rx[i].head = (u16)(5 + i);
            k->rx[i].crTail = (u16)(6 + i);
            obw_p16(buf + OBW_IDX_TR_HEAD + 2 * (2 + i), 5 + i);
            obw_p16(buf + OBW_IDX_CR_TAIL + 2 * (2 + i), 6 + i);
        }
        assert(obw_keep_check(k, buf) == 3); /* the buffer's own indices are not the record's */
        obw_p16(buf + OBW_IDX_TR_HEAD, 9);
        obw_p16(buf + OBW_IDX_CR_TAIL, 9);
        obw_p16(buf + OBW_IDX_CR_HEAD, 11); /* the module may have left events on the MCR */
        assert(obw_keep_check(k, buf) == 4);
        obw_p16(buf + OBW_IDX_TR_HEAD + 2, 30);
        obw_p16(buf + OBW_IDX_CR_TAIL + 2, 29);
        assert(obw_keep_check(k, buf) == 0); /* control rings only */
        obw_p16(buf + OBW_IDX_CR_HEAD + 2 * 3, OBW_RING_N); /* a module index outside its ring */
        assert(obw_keep_check(k, buf) == 5);
        obw_p16(buf + OBW_IDX_CR_HEAD + 2 * 3, 7);
        k->rx[2].bufOf[4] = OBW_RING_N - 1; /* not a buffer of the ring */
        assert(obw_keep_check(k, buf) == 5);
        k->rx[2].bufOf[4] = 30;
        k->dataOk = 1;
        assert(obw_keep_check(k, buf) == 6); /* no ring size */
        k->drxN = OBW_DRX_N;
        k->drxHead = 100;
        k->drxCrTail = 40;
        k->dtxCrTail = 3;
        obw_p16(buf + OBW_IDX_TR_HEAD + 2 * OBW_ID_DRX_TR, 100);
        obw_p16(buf + OBW_IDX_CR_TAIL + 2 * OBW_SLOT_DRX_CR, 40);
        obw_p16(buf + OBW_IDX_CR_TAIL + 2 * OBW_SLOT_DTX_CR, 3);
        obw_p16(buf + OBW_IDX_CR_HEAD + 2 * OBW_SLOT_DRX_CR, 55);
        assert(obw_keep_check(k, buf) == 7); /* 2048 buffers nobody has */
        for (i = 0; i < OBW_DRX_N; i++)
            k->rxPosted[i] = i >= 48;
        for (i = 0; i < 48; i++)
            k->rxFree[i] = (u16)i;
        k->rxFreeN = 48;
        assert(obw_keep_check(k, buf) == 0);
        k->rxFree[3] = 48; /* free and with the module at once */
        assert(obw_keep_check(k, buf) == 7);
        k->rxFree[3] = 3;
        k->rxFree[5] = OBW_DRX_N;
        assert(obw_keep_check(k, buf) == 7);
        k->rxFree[5] = 5;
        obw_p16(buf + OBW_IDX_TR_HEAD + 2 * OBW_ID_DRX_TR, 101);
        assert(obw_keep_check(k, buf) == 6);
        obw_p16(buf + OBW_IDX_TR_HEAD + 2 * OBW_ID_DRX_TR, 100);
        k->ver++;
        assert(obw_keep_check(k, buf) == 1); /* another build's record */
        k->ver--;
        assert(obw_keep_check(k, buf) == 0);
        assert(obw_start_mode(2, 0, 0) == OBW_START_COLD && obw_start_mode(2, 0, 2) == OBW_START_COLD); /* a fresh function, whatever is kept */
        assert(obw_start_mode(2, 2, 0) == OBW_START_WARM && obw_start_mode(2, 2, 2) == OBW_START_NONE && obw_start_mode(2, 1, 0) == OBW_START_NONE &&
               obw_start_mode(2, 4, 0) == OBW_START_NONE && obw_start_mode(3, 0, 0) == OBW_START_NONE && obw_start_mode(0, 0, 0) == OBW_START_NONE);
    }
    return 0;
}
