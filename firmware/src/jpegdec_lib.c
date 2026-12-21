// SPDX-License-Identifier: Apache-2.0
//
// JPEG_decode_fast420() and fast_put_mcu22_le() are adapted from
// DecodeJPEG() and JPEGPutMCU22() in bitbank2/JPEGDEC (src/jpeg.inl):
//   https://github.com/bitbank2/JPEGDEC
//   Copyright 2020 BitBank Software, Inc. All Rights Reserved.
//   Licensed under the Apache License, Version 2.0 (the "License");
//   you may not use this file except in compliance with the License.
//   You may obtain a copy of the License at
//      http://www.apache.org/licenses/LICENSE-2.0
//   (also in LICENSES/JPEGDEC-Apache-2.0.txt of this repository).
//   Unless required by applicable law or agreed to in writing, software
//   distributed under the License is distributed on an "AS IS" BASIS,
//   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
//   See the License for the specific language governing permissions and
//   limitations under the License.
//
// Modified by Shannon-toppo, 2026: a 4:2:0 RGB565 little-endian fast path with
// table-driven color conversion, and skipping of MCUs outside the round LCD.
// This file stays under the Apache License 2.0; the rest of pico-stream is MIT.
//
// Builds bitbank2/JPEGDEC's portable C core (its C API, no Arduino/C++).
// Compiled with -D__MCUXPRESSO so JPEGDEC.h takes its plain-C branch.
#include "jpeg.inl"

// --- Fast 4:2:0 RGB565 LE decode path + outside-circle MCU skip ------------
// Precomputed tables live in .bss (~6.5 KB total) to save flash and are
// populated once by JPEG_fast420_init().
static int16_t fast_cb_to_b[256];
static int16_t fast_cr_to_r[256];
static int16_t fast_cb_to_g[256];
static int16_t fast_cr_to_g[256];
static uint16_t fast_clip_r[768];
static uint16_t fast_clip_g[768];
static uint16_t fast_clip_b[768];
static uint8_t fast_tables_ready;

void JPEG_fast420_init(void)
{
    int i;
    for (i = 0; i < 256; i++) {
        int d = i - 128;
        // Pre-add the +256 clip-table offset here so the inner loop needs no offset add.
        fast_cb_to_b[i] = (int16_t)(256 + ((7258 * d + 2048) >> 12));
        fast_cr_to_r[i] = (int16_t)(256 + ((5742 * d + 2048) >> 12));
        fast_cb_to_g[i] = (int16_t)(256 + ((-1409 * d + 1024) >> 12));
        fast_cr_to_g[i] = (int16_t)((-2925 * d + 1024) >> 12);
    }
    for (i = 0; i < 768; i++) {
        int v = i - 256;
        if (v < 0) v = 0;
        else if (v > 255) v = 255;
        fast_clip_r[i] = (uint16_t)((v & 0xF8) << 8);
        fast_clip_g[i] = (uint16_t)((v & 0xFC) << 3);
        fast_clip_b[i] = (uint16_t)(v >> 3);
    }
    fast_tables_ready = 1;
}

static __attribute__((noinline)) void fast_put_quad_le(
    const uint8_t *qy, const uint8_t *qcb, const uint8_t *qcr, uint32_t *qout, int stride)
{
    int row, col;
    for (row = 0; row < 4; row++) {
        uint32_t *d0 = qout;
        uint32_t *d1 = qout + stride;
        for (col = 0; col < 4; col++) {
            int cb = qcb[col];
            int cr = qcr[col];
            const uint16_t *tr = &fast_clip_r[fast_cr_to_r[cr]];
            const uint16_t *tg = &fast_clip_g[fast_cb_to_g[cb] + fast_cr_to_g[cr]];
            const uint16_t *tb = &fast_clip_b[fast_cb_to_b[cb]];
            int ya = qy[0];
            int yb = qy[1];
            int yc = qy[8];
            int yd = qy[9];
            uint32_t pa = (uint32_t)(tr[ya] | tg[ya] | tb[ya]);
            uint32_t pb = (uint32_t)(tr[yb] | tg[yb] | tb[yb]);
            uint32_t pc = (uint32_t)(tr[yc] | tg[yc] | tb[yc]);
            uint32_t pd = (uint32_t)(tr[yd] | tg[yd] | tb[yd]);
            d0[col] = pa | (pb << 16);
            d1[col] = pc | (pd << 16);
            qy += 2;
        }
        qy += 8;
        qcb += 8;
        qcr += 8;
        qout += stride * 2;
    }
}

static void fast_put_mcu22_le(JPEGIMAGE *pJPEG, int x, int iPitch)
{
    if (x + 16 > iPitch) {
        JPEGPutMCU22(pJPEG, x, iPitch);
        return;
    }

    const uint8_t *pY = (const uint8_t *)&pJPEG->sMCUs[MCU0];
    const uint8_t *pCb = (const uint8_t *)&pJPEG->sMCUs[MCU4];
    const uint8_t *pCr = (const uint8_t *)&pJPEG->sMCUs[MCU5];
    const int stride = iPitch >> 1;  // in 32-bit (2-pixel) words
    uint32_t *out_base = (uint32_t *)&pJPEG->usPixels[x];

    fast_put_quad_le(pY, pCb, pCr, out_base, stride);
    fast_put_quad_le(pY + DCTSIZE * 2, pCb + 4, pCr + 4, out_base + 4, stride);
    fast_put_quad_le(pY + DCTSIZE * 4, pCb + 32, pCr + 32, out_base + stride * 8, stride);
    fast_put_quad_le(pY + DCTSIZE * 6, pCb + 36, pCr + 36, out_base + stride * 8 + 4, stride);
}

static void fast_fill_dc_block(int16_t *mcu, uint8_t val)
{
    uint32_t l = (uint32_t)val * 0x01010101u;
    uint32_t *pl = (uint32_t *)mcu;
    int i;
    for (i = 0; i < 16; i++) pl[i] = l;
}

int JPEG_decode_fast420(JPEGIMAGE *pJPEG, int x_off, int y_off, int iOptions,
                        const int16_t *span_lo, const int16_t *span_hi, int panel_h)
{
    if (pJPEG->ucSubSample != 0x22 || pJPEG->ucMode != 0xc0 || pJPEG->ucNumComponents != 3 ||
        pJPEG->ucPixelType != RGB565_LITTLE_ENDIAN ||
        (iOptions & (JPEG_SCALE_HALF | JPEG_SCALE_QUARTER | JPEG_SCALE_EIGHTH |
                     JPEG_EXIF_THUMBNAIL | JPEG_LUMA_ONLY)) ||
        pJPEG->pFramebuffer != NULL) {
        return JPEG_decode(pJPEG, x_off, y_off, iOptions);
    }

    if (!fast_tables_ready) {
        JPEG_fast420_init();
    }

    pJPEG->iXOffset = x_off;
    pJPEG->iYOffset = y_off;
    pJPEG->iOptions = iOptions;

    int cx = (pJPEG->iWidth + 15) >> 4;
    int cy = (pJPEG->iCropY + pJPEG->iCropCY + 15) >> 4;
    int iMCUCount = MAX_BUFFERED_PIXELS / (16 * 16);
    int iDMASize = 0, iDMAOffset = 0;
    if (iMCUCount > cx) iMCUCount = cx;
    if (iMCUCount > pJPEG->iMaxMCUs) {
        iMCUCount = pJPEG->iMaxMCUs;
    } else if (iOptions & JPEG_USES_DMA) {
        iMCUCount /= 2;
        iDMASize = MAX_BUFFERED_PIXELS / 2;
    }
    if (pJPEG->iCropCX != pJPEG->iWidth) {
        if (iMCUCount * 16 > pJPEG->iCropCX) {
            iMCUCount = pJPEG->iCropCX / 16;
        }
    }
    if (iMCUCount < 1) {
        return JPEG_decode(pJPEG, x_off, y_off, iOptions);
    }

    JPEGFixQuantD(pJPEG);
    pJPEG->bb.ulBits = MOTOLONG(&pJPEG->ucFileBuf[0]);
    pJPEG->bb.pBuf = pJPEG->ucFileBuf;
    pJPEG->bb.ulBitOff = 0;

    unsigned char cDCTable0 = pJPEG->JPCI[0].dc_tbl_no;
    unsigned char cACTable0 = pJPEG->JPCI[0].ac_tbl_no;
    unsigned char cDCTable1 = pJPEG->JPCI[1].dc_tbl_no;
    unsigned char cACTable1 = pJPEG->JPCI[1].ac_tbl_no;
    unsigned char cDCTable2 = pJPEG->JPCI[2].dc_tbl_no;
    unsigned char cACTable2 = pJPEG->JPCI[2].ac_tbl_no;
    int q0 = pJPEG->JPCI[0].quant_tbl_no;
    int q1 = pJPEG->JPCI[1].quant_tbl_no;
    int q2 = pJPEG->JPCI[2].quant_tbl_no;
    int iQuant1 = pJPEG->sQuantTable[q0 * DCTSIZE];
    int iQuant2 = pJPEG->sQuantTable[q1 * DCTSIZE];
    int iQuant3 = pJPEG->sQuantTable[q2 * DCTSIZE];

    int iDCPred0 = 0, iDCPred1 = 0, iDCPred2 = 0;
    int iErr = 0;
    int bContinue = 1;
    uint16_t *pAlignedPixels = pJPEG->usPixels;
    pJPEG->iResCount = pJPEG->iResInterval;

    JPEGDRAW jd;
    jd.iBpp = 16;
    jd.pPixels = pJPEG->usPixels;
    jd.iHeight = 16;

    for (int y = 0; y < cy && bContinue && iErr == 0; y++) {
        int bSkipRow = (y * 16 < pJPEG->iCropY);
        int my = y_off + (y * 16 - pJPEG->iCropY);
        int row_lo = 0x7fff, row_hi = -1;
        int row_offscreen = 0;
        if (span_lo != NULL && span_hi != NULL) {
            if (my >= panel_h || my + 15 < 0) {
                row_offscreen = 1;
            } else {
                int r0 = my < 0 ? 0 : my;
                int r1 = my + 15;
                if (r1 >= panel_h) r1 = panel_h - 1;
                for (int r = r0; r <= r1; r++) {
                    if (span_lo[r] <= span_hi[r]) {
                        if (span_lo[r] < row_lo) row_lo = span_lo[r];
                        if (span_hi[r] > row_hi) row_hi = span_hi[r];
                    }
                }
                if (row_hi < row_lo) row_offscreen = 1;
            }
        }

        jd.x = x_off;
        int xoff = 0;
        int iPitch = iMCUCount * 16;

        for (int x = 0; x < cx && bContinue && iErr == 0; x++) {
            pJPEG->usPixels = &pAlignedPixels[iDMAOffset];

            int crop_skip = (bSkipRow || x * 16 < pJPEG->iCropX ||
                             x * 16 > pJPEG->iCropX + pJPEG->iCropCX);
            int circle_skip = 0;
            if (!crop_skip && span_lo != NULL && span_hi != NULL) {
                int mx = x_off + (x * 16 - pJPEG->iCropX);
                if (row_offscreen || mx + 15 < row_lo || mx > row_hi) {
                    circle_skip = 1;
                }
            }

            if (crop_skip || circle_skip) {
                pJPEG->ucACTable = cACTable0;
                pJPEG->ucDCTable = cDCTable0;
                iErr = JPEGDecodeMCU(pJPEG, MCU_SKIP, &iDCPred0);
                iErr |= JPEGDecodeMCU(pJPEG, MCU_SKIP, &iDCPred0);
                iErr |= JPEGDecodeMCU(pJPEG, MCU_SKIP, &iDCPred0);
                iErr |= JPEGDecodeMCU(pJPEG, MCU_SKIP, &iDCPred0);
                pJPEG->ucACTable = cACTable1;
                pJPEG->ucDCTable = cDCTable1;
                iErr |= JPEGDecodeMCU(pJPEG, MCU_SKIP, &iDCPred1);
                pJPEG->ucACTable = cACTable2;
                pJPEG->ucDCTable = cDCTable2;
                iErr |= JPEGDecodeMCU(pJPEG, MCU_SKIP, &iDCPred2);
                if (iErr != 0) break;
                if (!crop_skip) {
                    // Advance xoff so draw_block alignment and jd.x stay intact.
                    xoff += 16;
                }
            } else {
                uint8_t y0 = 0, y1 = 0, y2 = 0, y3 = 0, cb = 0, cr = 0;
                uint8_t dc_mask = 0;

                pJPEG->ucACTable = cACTable0;
                pJPEG->ucDCTable = cDCTable0;

                if ((iErr = JPEGDecodeMCU(pJPEG, MCU0, &iDCPred0)) != 0) break;
                if (pJPEG->u16MCUFlags == 0) {
                    y0 = ucRangeTable[((iDCPred0 * iQuant1) >> 5) & 0x3ff];
                    dc_mask |= 1u << 0;
                } else {
                    JPEGIDCT(pJPEG, MCU0, q0);
                }

                if ((iErr = JPEGDecodeMCU(pJPEG, MCU1, &iDCPred0)) != 0) break;
                if (pJPEG->u16MCUFlags == 0) {
                    y1 = ucRangeTable[((iDCPred0 * iQuant1) >> 5) & 0x3ff];
                    dc_mask |= 1u << 1;
                } else {
                    JPEGIDCT(pJPEG, MCU1, q0);
                }

                if ((iErr = JPEGDecodeMCU(pJPEG, MCU2, &iDCPred0)) != 0) break;
                if (pJPEG->u16MCUFlags == 0) {
                    y2 = ucRangeTable[((iDCPred0 * iQuant1) >> 5) & 0x3ff];
                    dc_mask |= 1u << 2;
                } else {
                    JPEGIDCT(pJPEG, MCU2, q0);
                }

                if ((iErr = JPEGDecodeMCU(pJPEG, MCU3, &iDCPred0)) != 0) break;
                if (pJPEG->u16MCUFlags == 0) {
                    y3 = ucRangeTable[((iDCPred0 * iQuant1) >> 5) & 0x3ff];
                    dc_mask |= 1u << 3;
                } else {
                    JPEGIDCT(pJPEG, MCU3, q0);
                }

                pJPEG->ucACTable = cACTable1;
                pJPEG->ucDCTable = cDCTable1;
                if ((iErr = JPEGDecodeMCU(pJPEG, MCU4, &iDCPred1)) != 0) break;
                if (pJPEG->u16MCUFlags == 0) {
                    cb = ucRangeTable[((iDCPred1 * iQuant2) >> 5) & 0x3ff];
                    dc_mask |= 1u << 4;
                } else {
                    JPEGIDCT(pJPEG, MCU4, q1);
                }

                pJPEG->ucACTable = cACTable2;
                pJPEG->ucDCTable = cDCTable2;
                if ((iErr = JPEGDecodeMCU(pJPEG, MCU5, &iDCPred2)) != 0) break;
                if (pJPEG->u16MCUFlags == 0) {
                    cr = ucRangeTable[((iDCPred2 * iQuant3) >> 5) & 0x3ff];
                    dc_mask |= 1u << 5;
                } else {
                    JPEGIDCT(pJPEG, MCU5, q2);
                }

                if (dc_mask == 0x3Fu && xoff + 16 <= iPitch) {
                    // All 6 blocks are DC-only: fill 4 solid 8x8 quadrants directly.
                    const uint16_t *tr = &fast_clip_r[fast_cr_to_r[cr]];
                    const uint16_t *tg = &fast_clip_g[fast_cb_to_g[cb] + fast_cr_to_g[cr]];
                    const uint16_t *tb = &fast_clip_b[fast_cb_to_b[cb]];
                    uint32_t c0 = (uint32_t)(tr[y0] | tg[y0] | tb[y0]);
                    uint32_t c1 = (uint32_t)(tr[y1] | tg[y1] | tb[y1]);
                    uint32_t c2 = (uint32_t)(tr[y2] | tg[y2] | tb[y2]);
                    uint32_t c3 = (uint32_t)(tr[y3] | tg[y3] | tb[y3]);
                    uint32_t p0 = c0 | (c0 << 16);
                    uint32_t p1 = c1 | (c1 << 16);
                    uint32_t p2 = c2 | (c2 << 16);
                    uint32_t p3 = c3 | (c3 << 16);
                    int stride = iPitch >> 1;
                    uint32_t *dst = (uint32_t *)&pJPEG->usPixels[xoff];
                    for (int r = 0; r < 8; r++) {
                        dst[0] = p0; dst[1] = p0; dst[2] = p0; dst[3] = p0;
                        dst[4] = p1; dst[5] = p1; dst[6] = p1; dst[7] = p1;
                        dst += stride;
                    }
                    for (int r = 0; r < 8; r++) {
                        dst[0] = p2; dst[1] = p2; dst[2] = p2; dst[3] = p2;
                        dst[4] = p3; dst[5] = p3; dst[6] = p3; dst[7] = p3;
                        dst += stride;
                    }
                } else {
                    if (dc_mask & (1u << 0)) fast_fill_dc_block(&pJPEG->sMCUs[MCU0], y0);
                    if (dc_mask & (1u << 1)) fast_fill_dc_block(&pJPEG->sMCUs[MCU1], y1);
                    if (dc_mask & (1u << 2)) fast_fill_dc_block(&pJPEG->sMCUs[MCU2], y2);
                    if (dc_mask & (1u << 3)) fast_fill_dc_block(&pJPEG->sMCUs[MCU3], y3);
                    if (dc_mask & (1u << 4)) fast_fill_dc_block(&pJPEG->sMCUs[MCU4], cb);
                    if (dc_mask & (1u << 5)) fast_fill_dc_block(&pJPEG->sMCUs[MCU5], cr);
                    fast_put_mcu22_le(pJPEG, xoff, iPitch);
                }
                xoff += 16;
            }

            if ((xoff == iPitch || x == cx - 1) && !crop_skip) {
                jd.iWidth = jd.iWidthUsed = iPitch;
                jd.pUser = pJPEG->pUser;
                if (((jd.x - pJPEG->iXOffset) + iPitch) > pJPEG->iWidth) {
                    jd.iWidthUsed = pJPEG->iWidth - (jd.x - pJPEG->iXOffset);
                } else if (((jd.x - pJPEG->iXOffset) + iPitch) > pJPEG->iCropCX) {
                    jd.iWidthUsed = pJPEG->iCropCX - (jd.x - pJPEG->iXOffset);
                }
                jd.y = pJPEG->iYOffset + (y * 16) - pJPEG->iCropY;
                if ((jd.y - pJPEG->iYOffset + 16) > pJPEG->iHeight) {
                    jd.iHeight = pJPEG->iHeight - (jd.y - pJPEG->iYOffset);
                }
                jd.pPixels = pJPEG->usPixels;
                bContinue = (*pJPEG->pfnDraw)(&jd);
                iDMAOffset ^= iDMASize;
                jd.x += iPitch;
                if (pJPEG->iCropCX != (cx * 16) &&
                    (iPitch + jd.x) > (pJPEG->iCropX + pJPEG->iCropCX)) {
                    iPitch = pJPEG->iCropCX - (jd.x - pJPEG->iXOffset);
                } else if ((cx - 1 - x) < iMCUCount) {
                    iPitch = (cx - 1 - x) * 16;
                }
                xoff = 0;
                if (iPitch & 15) {
                    iPitch = (iPitch + 15) & ~15;
                }
            }

            if (pJPEG->iResInterval) {
                if (--pJPEG->iResCount == 0) {
                    pJPEG->iResCount = pJPEG->iResInterval;
                    iDCPred0 = iDCPred1 = iDCPred2 = 0;
                    if (pJPEG->bb.ulBitOff & 7) {
                        pJPEG->bb.ulBitOff += (8 - (pJPEG->bb.ulBitOff & 7));
                    }
                }
            }
            if (pJPEG->iVLCOff >= FILE_HIGHWATER) {
                JPEGGetMoreData(pJPEG);
            }
        }
    }

    if (iErr != 0) {
        pJPEG->iError = JPEG_DECODE_ERROR;
        return 0;
    }
    return 1;
}
