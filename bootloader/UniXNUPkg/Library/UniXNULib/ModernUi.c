/** @file
  Modern 1080x2340 Liquid Glass multi-OS boot UI renderer for UniXNU v2.0.
  Uses pure integer/fixed-point alpha blending, antialiased rounded rectangles,
  pre-baked NotoSans antialiased glyphs, and 4x-supersampled RGBA icons from
  ThemeAssets.h. Double-buffered via Ui->BackBuffer + Ui->BgBuffer.

  Copyright (c) 2026, UniXNU contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Internal.h"
#include "ThemeAssets.h"

typedef struct {
  UINT8  R;
  UINT8  G;
  UINT8  B;
  UINT8  A;
} RGBA;

typedef struct {
  INT32  X;
  INT32  Y;
  INT32  W;
  INT32  H;
  INT32  R;
  BOOLEAN Compact;  ///< TRUE for bottom 3 square utility cards.
} CARD_RECT;

STATIC
UINT32
IntSqrt32 (
  IN UINT32  N
  )
{
  UINT32  X;
  UINT32  Y;

  if (N == 0) {
    return 0;
  }

  X = N;
  Y = (X + 1) >> 1;
  while (Y < X) {
    X = Y;
    Y = (X + N / X) >> 1;
  }

  return X;
}

STATIC
inline
VOID
BlendPixel (
  IN OUT EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Dst,
  IN     UINT8                          R,
  IN     UINT8                          G,
  IN     UINT8                          B,
  IN     UINT8                          A
  )
{
  UINT32  Inv;

  if (A == 0) {
    return;
  }

  if (A == 255) {
    Dst->Red   = R;
    Dst->Green = G;
    Dst->Blue  = B;
    return;
  }

  Inv        = 255 - A;
  Dst->Red   = (UINT8)((R * A + Dst->Red * Inv + 127) / 255);
  Dst->Green = (UINT8)((G * A + Dst->Green * Inv + 127) / 255);
  Dst->Blue  = (UINT8)((B * A + Dst->Blue * Inv + 127) / 255);
}

STATIC
VOID
BlitRegion (
  IN UNIXNU_UI  *Ui,
  IN INT32      X,
  IN INT32      Y,
  IN INT32      W,
  IN INT32      H
  )
{
  if ((Ui->BackBuffer == NULL) || (Ui->Gop == NULL)) {
    return;
  }

  if (X < 0) {
    W += X;
    X  = 0;
  }

  if (Y < 0) {
    H += Y;
    Y  = 0;
  }

  if ((X >= (INT32)Ui->Width) || (Y >= (INT32)Ui->Height) || (W <= 0) || (H <= 0)) {
    return;
  }

  if (X + W > (INT32)Ui->Width) {
    W = (INT32)Ui->Width - X;
  }

  if (Y + H > (INT32)Ui->Height) {
    H = (INT32)Ui->Height - Y;
  }

  Ui->Gop->Blt (
             Ui->Gop,
             Ui->BackBuffer,
             EfiBltBufferToVideo,
             (UINTN)X,
             (UINTN)Y,
             (UINTN)X,
             (UINTN)Y,
             (UINTN)W,
             (UINTN)H,
             Ui->Width * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL)
             );
}

STATIC
VOID
RestoreBgRegion (
  IN UNIXNU_UI  *Ui,
  IN INT32      X,
  IN INT32      Y,
  IN INT32      W,
  IN INT32      H
  )
{
  INT32  Row;

  if ((Ui->BackBuffer == NULL) || (Ui->BgBuffer == NULL)) {
    return;
  }

  if (X < 0) {
    W += X;
    X  = 0;
  }

  if (Y < 0) {
    H += Y;
    Y  = 0;
  }

  if ((X >= (INT32)Ui->Width) || (Y >= (INT32)Ui->Height) || (W <= 0) || (H <= 0)) {
    return;
  }

  if (X + W > (INT32)Ui->Width) {
    W = (INT32)Ui->Width - X;
  }

  if (Y + H > (INT32)Ui->Height) {
    H = (INT32)Ui->Height - Y;
  }

  for (Row = Y; Row < Y + H; Row++) {
    CopyMem (
      &Ui->BackBuffer[Row * (INT32)Ui->Width + X],
      &Ui->BgBuffer[Row * (INT32)Ui->Width + X],
      (UINTN)W * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL)
      );
  }
}

//
// Signed-distance antialiased rounded rectangle with optional border and
// vertical top-to-bottom subtle glass highlight gradient.
//
STATIC
VOID
DrawRoundRect (
  IN UNIXNU_UI  *Ui,
  IN INT32      X,
  IN INT32      Y,
  IN INT32      W,
  IN INT32      H,
  IN INT32      Radius,
  IN RGBA       FillTop,
  IN RGBA       FillBot,
  IN RGBA       Border,
  IN INT32      BorderPx
  )
{
  INT32  Px;
  INT32  Py;
  INT32  X0;
  INT32  Y0;
  INT32  X1;
  INT32  Y1;
  INT32  R;
  INT32  InnerX0;
  INT32  InnerX1;
  INT32  InnerY0;
  INT32  InnerY1;
  INT32  R8;
  INT32  Border8;

  if ((Ui->BackBuffer == NULL) || (W <= 0) || (H <= 0)) {
    return;
  }

  R = Radius;
  if (R * 2 > W) {
    R = W / 2;
  }

  if (R * 2 > H) {
    R = H / 2;
  }

  X0 = MAX (X, 0);
  Y0 = MAX (Y, 0);
  X1 = MIN (X + W, (INT32)Ui->Width);
  Y1 = MIN (Y + H, (INT32)Ui->Height);

  InnerX0 = X + R;
  InnerX1 = X + W - 1 - R;
  InnerY0 = Y + R;
  InnerY1 = Y + H - 1 - R;
  R8      = R * 8;
  Border8 = BorderPx * 8;

  for (Py = Y0; Py < Y1; Py++) {
    INT32                          Dy;
    INT32                          T;
    UINT8                          Fr;
    UINT8                          Fg;
    UINT8                          Fb;
    UINT8                          Fa;
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *RowPtr;

    Dy = 0;
    if (Py < InnerY0) {
      Dy = InnerY0 - Py;
    } else if (Py > InnerY1) {
      Dy = Py - InnerY1;
    }

    T  = (H > 1) ? ((Py - Y) * 255) / (H - 1) : 0;
    Fr = (UINT8)((FillTop.R * (255 - T) + FillBot.R * T) / 255);
    Fg = (UINT8)((FillTop.G * (255 - T) + FillBot.G * T) / 255);
    Fb = (UINT8)((FillTop.B * (255 - T) + FillBot.B * T) / 255);
    Fa = (UINT8)((FillTop.A * (255 - T) + FillBot.A * T) / 255);

    RowPtr = &Ui->BackBuffer[Py * (INT32)Ui->Width];

    for (Px = X0; Px < X1; Px++) {
      INT32  Dx;
      INT32  Dist8;
      INT32  EdgeDist8;
      UINT8  Cov;

      Dx = 0;
      if (Px < InnerX0) {
        Dx = InnerX0 - Px;
      } else if (Px > InnerX1) {
        Dx = Px - InnerX1;
      }

      if ((Dx == 0) && (Dy == 0)) {
        //
        // Fast path: interior far from rounded corners.
        //
        INT32  MinEdge = MIN (MIN (Px - X, (X + W - 1) - Px), MIN (Py - Y, (Y + H - 1) - Py));
        if ((Border.A > 0) && (MinEdge < BorderPx)) {
          BlendPixel (&RowPtr[Px], Border.R, Border.G, Border.B, Border.A);
        } else if (Fa > 0) {
          BlendPixel (&RowPtr[Px], Fr, Fg, Fb, Fa);
        }

        continue;
      }

      if ((Dx > 0) && (Dy > 0)) {
        Dist8 = (INT32)IntSqrt32 ((UINT32)((Dx * Dx + Dy * Dy) * 64));
      } else {
        Dist8 = MAX (Dx, Dy) * 8;
      }

      //
      // EdgeDist8 > 0 means outside the rounded rect; <= 0 means inside.
      //
      EdgeDist8 = Dist8 - R8;
      if (EdgeDist8 >= 8) {
        continue;
      }

      if (EdgeDist8 <= 0) {
        Cov = 255;
      } else {
        Cov = (UINT8)(((8 - EdgeDist8) * 255) / 8);
      }

      if ((Border.A > 0) && (EdgeDist8 > -Border8)) {
        UINT8  Ba = (UINT8)((Border.A * Cov) / 255);
        BlendPixel (&RowPtr[Px], Border.R, Border.G, Border.B, Ba);
      } else if (Fa > 0) {
        UINT8  Pa = (UINT8)((Fa * Cov) / 255);
        BlendPixel (&RowPtr[Px], Fr, Fg, Fb, Pa);
      }
    }
  }
}

//
// Soft outer glow halo around a selected card.
//
STATIC
VOID
DrawGlowHalo (
  IN UNIXNU_UI  *Ui,
  IN INT32      X,
  IN INT32      Y,
  IN INT32      W,
  IN INT32      H,
  IN INT32      Radius,
  IN UINT8      R,
  IN UINT8      G,
  IN UINT8      B
  )
{
  INT32  Step;

  for (Step = 14; Step >= 2; Step -= 3) {
    UINT8  Alpha = (UINT8)(36 - Step * 2);
    RGBA   Zero  = { 0, 0, 0, 0 };
    RGBA   Glow  = { R, G, B, Alpha };
    DrawRoundRect (Ui, X - Step, Y - Step, W + Step * 2, H + Step * 2, Radius + Step, Zero, Zero, Glow, 3);
  }
}

STATIC
VOID
DrawRgbaIcon (
  IN UNIXNU_UI             *Ui,
  IN CONST UNIXNU_RGBA_ICON *Icon,
  IN INT32                 X,
  IN INT32                 Y
  )
{
  INT32        Ix;
  INT32        Iy;
  CONST UINT8  *Src;

  if ((Ui->BackBuffer == NULL) || (Icon == NULL)) {
    return;
  }

  for (Iy = 0; Iy < (INT32)Icon->H; Iy++) {
    INT32  Py = Y + Iy;
    if ((Py < 0) || (Py >= (INT32)Ui->Height)) {
      continue;
    }

    for (Ix = 0; Ix < (INT32)Icon->W; Ix++) {
      INT32  Px = X + Ix;
      if ((Px < 0) || (Px >= (INT32)Ui->Width)) {
        continue;
      }

      Src = &Icon->Rgba[(Iy * Icon->W + Ix) * 4];
      if (Src[3] > 0) {
        BlendPixel (&Ui->BackBuffer[Py * (INT32)Ui->Width + Px], Src[0], Src[1], Src[2], Src[3]);
      }
    }
  }
}

STATIC
INT32
MeasureAaText (
  IN CONST UNIXNU_AA_FONT  *Font,
  IN CONST CHAR16          *Text
  )
{
  INT32   Width = 0;
  UINTN   I;
  CHAR16  C;

  if ((Font == NULL) || (Text == NULL)) {
    return 0;
  }

  for (I = 0; Text[I] != L'\0'; I++) {
    C      = Text[I];
    Width += Font->Glyphs[((C >= 0x20) && (C <= 0x7E)) ? (C - 0x20) : ('?' - 0x20)].Adv;
  }

  return Width;
}

STATIC
INT32
DrawAaText (
  IN UNIXNU_UI             *Ui,
  IN CONST UNIXNU_AA_FONT  *Font,
  IN INT32                 X,
  IN INT32                 Y,
  IN CONST CHAR16          *Text,
  IN RGBA                  Color,
  IN INT32                 MaxWidth
  )
{
  INT32                   PenX = X;
  UINTN                   I;
  CHAR16                  C;
  CONST UNIXNU_AA_GLYPH   *G;
  CONST UINT8             *Blob;
  INT32                   Gx;
  INT32                   Gy;

  if ((Ui->BackBuffer == NULL) || (Font == NULL) || (Text == NULL)) {
    return 0;
  }

  for (I = 0; Text[I] != L'\0'; I++) {
    C = Text[I];
    G = &Font->Glyphs[((C >= 0x20) && (C <= 0x7E)) ? (C - 0x20) : ('?' - 0x20)];
    if ((MaxWidth > 0) && (PenX - X + G->Adv > MaxWidth)) {
      break;
    }

    if ((G->W > 0) && (G->H > 0)) {
      Blob = &Font->Blobs[G->Off];
      for (Gy = 0; Gy < (INT32)G->H; Gy++) {
        INT32  Py = Y + G->YOff + Gy;
        if ((Py < 0) || (Py >= (INT32)Ui->Height)) {
          continue;
        }

        for (Gx = 0; Gx < (INT32)G->W; Gx++) {
          INT32  Px = PenX + G->XOff + Gx;
          UINT8  Cov;
          if ((Px < 0) || (Px >= (INT32)Ui->Width)) {
            continue;
          }

          Cov = Blob[Gy * G->W + Gx];
          if (Cov > 0) {
            UINT8  A = (UINT8)((Cov * Color.A) / 255);
            BlendPixel (&Ui->BackBuffer[Py * (INT32)Ui->Width + Px], Color.R, Color.G, Color.B, A);
          }
        }
      }
    }

    PenX += G->Adv;
  }

  return PenX - X;
}

STATIC
VOID
DrawAaTextCentered (
  IN UNIXNU_UI             *Ui,
  IN CONST UNIXNU_AA_FONT  *Font,
  IN INT32                 CenterX,
  IN INT32                 Y,
  IN CONST CHAR16          *Text,
  IN RGBA                  Color,
  IN INT32                 MaxWidth
  )
{
  INT32  W = MeasureAaText (Font, Text);
  if ((MaxWidth > 0) && (W > MaxWidth)) {
    W = MaxWidth;
  }

  DrawAaText (Ui, Font, CenterX - W / 2, Y, Text, Color, MaxWidth);
}

//
// Bake the dark obsidian gradient + soft top cyan/indigo ambient glow once.
//
STATIC
VOID
BakeBackground (
  IN UNIXNU_UI  *Ui
  )
{
  INT32  W = (INT32)Ui->Width;
  INT32  H = (INT32)Ui->Height;
  INT32  Px;
  INT32  Py;
  INT32  Cx = W / 2;
  INT32  Cy = H / 8;

  for (Py = 0; Py < H; Py++) {
    INT32                          T;
    INT32                          BaseR;
    INT32                          BaseG;
    INT32                          BaseB;
    INT32                          Dy = (Py - Cy) / 2;
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Row = &Ui->BgBuffer[Py * W];

    T     = (Py * 255) / MAX (H - 1, 1);
    BaseR = 7 + (T * 5) / 255;
    BaseG = 11 + (T * 7) / 255;
    BaseB = 19 + (T * 12) / 255;

    for (Px = 0; Px < W; Px++) {
      INT32  Dx   = (Px - Cx) / 2;
      INT32  D2   = Dx * Dx + Dy * Dy;
      INT32  Glow = 0;
      INT32  R    = BaseR;
      INT32  G    = BaseG;
      INT32  B    = BaseB;

      //
      // Top ambient radial cyan-slate glow (radius ~640px).
      //
      if (D2 < 110000) {
        Glow = ((110000 - D2) * 32) / 110000;
        R   += Glow / 3;
        G   += (Glow * 3) / 4;
        B   += (Glow * 5) / 4;
      }

      Row[Px].Red      = (UINT8)MIN (R, 255);
      Row[Px].Green    = (UINT8)MIN (G, 255);
      Row[Px].Blue     = (UINT8)MIN (B, 255);
      Row[Px].Reserved = 0;
    }
  }
}

STATIC
VOID
ComputeCardRect (
  IN  UNIXNU_UI      *Ui,
  IN  UNIXNU_CONFIG  *Config,
  IN  UINTN          Index,
  OUT CARD_RECT      *Rect
  )
{
  INT32  W      = (INT32)Ui->Width;
  INT32  Margin = (W >= 1000) ? 66 : (W / 16);
  INT32  FullW  = W - 2 * Margin;

  //
  // Standard 5-card 2+3 Liquid Glass layout (iOS + Android on top,
  // Recovery / Fastboot / Power Off across the bottom row).
  //
  if (Config->EntryCount == 5) {
    if (Index == 0) {
      Rect->X       = Margin;
      Rect->Y       = 636;
      Rect->W       = FullW;
      Rect->H       = 368;
      Rect->R       = 38;
      Rect->Compact = FALSE;
      return;
    }

    if (Index == 1) {
      Rect->X       = Margin;
      Rect->Y       = 1048;
      Rect->W       = FullW;
      Rect->H       = 292;
      Rect->R       = 38;
      Rect->Compact = FALSE;
      return;
    }

    {
      INT32  Gap  = 28;
      INT32  ColW = (FullW - Gap * 2) / 3;
      INT32  Col  = (INT32)(Index - 2);

      Rect->X       = Margin + Col * (ColW + Gap);
      Rect->Y       = 1404;
      Rect->W       = ColW;
      Rect->H       = 356;
      Rect->R       = 34;
      Rect->Compact = TRUE;
      return;
    }
  }

  //
  // Fallback vertical stack for Tools submenu or custom entry counts.
  //
  {
    INT32  CardH = 180;
    INT32  Gap   = 26;

    Rect->X       = Margin;
    Rect->Y       = 566 + (INT32)Index * (CardH + Gap);
    Rect->W       = FullW;
    Rect->H       = CardH;
    Rect->R       = 30;
    Rect->Compact = FALSE;
  }
}

STATIC
CONST UNIXNU_RGBA_ICON *
ResolveEntryIcon (
  IN UNIXNU_ENTRY  *Entry
  )
{
  if (Entry->Icon != NULL) {
    if (AsciiStrCmp (Entry->Icon, "ios") == 0) {
      return &mIconIos;
    }

    if (AsciiStrCmp (Entry->Icon, "android") == 0) {
      return &mIconAndroid;
    }

    if (AsciiStrCmp (Entry->Icon, "recovery") == 0) {
      return &mIconRecovery;
    }

    if (AsciiStrCmp (Entry->Icon, "fastboot") == 0) {
      return &mIconFastboot;
    }

    if (AsciiStrCmp (Entry->Icon, "power") == 0) {
      return &mIconPower;
    }
  }

  if (Entry->Type == UniXNUEntryXnu) {
    return &mIconIos;
  }

  if (Entry->Type == UniXNUEntryLinux) {
    return &mIconAndroid;
  }

  if (Entry->Type == UniXNUEntryAction) {
    switch (Entry->Action) {
      case UniXNUActionRecovery:
        return &mIconRecovery;
      case UniXNUActionFastboot:
        return &mIconFastboot;
      case UniXNUActionShutdown:
        return &mIconPower;
      default:
        return &mIconRecovery;
    }
  }

  return &mIconAndroid;
}

STATIC
VOID
ResolveEntryAccent (
  IN  UNIXNU_ENTRY  *Entry,
  OUT UINT8         *R,
  OUT UINT8         *G,
  OUT UINT8         *B
  )
{
  if ((Entry->Icon != NULL) && (AsciiStrCmp (Entry->Icon, "android") == 0)) {
    *R = 52;  *G = 211; *B = 153; // Emerald
    return;
  }

  if (Entry->Type == UniXNUEntryAction) {
    switch (Entry->Action) {
      case UniXNUActionRecovery:
        *R = 251; *G = 191; *B = 36;  // Amber
        return;
      case UniXNUActionFastboot:
        *R = 167; *G = 139; *B = 250; // Violet
        return;
      case UniXNUActionShutdown:
        *R = 248; *G = 113; *B = 113; // Coral Red
        return;
      default:
        break;
    }
  }

  if (Entry->Type == UniXNUEntryLinux) {
    *R = 52;  *G = 211; *B = 153;
    return;
  }

  // Default glacier cyan (#38BDF8) for iOS / XNU
  *R = 56;  *G = 189; *B = 248;
}

STATIC
CONST CHAR16 *
ResolveSubtitle (
  IN UNIXNU_ENTRY  *Entry
  )
{
  if ((Entry->Subtitle != NULL) && (Entry->Subtitle[0] != L'\0')) {
    return Entry->Subtitle;
  }

  if (Entry->Type == UniXNUEntryXnu) {
    return L"Darwin XNU  |  Native Dual-Boot";
  }

  if (Entry->Type == UniXNUEntryLinux) {
    return L"MIUI / Android  |  System Partition";
  }

  if (Entry->Type == UniXNUEntryAction) {
    switch (Entry->Action) {
      case UniXNUActionRecovery:
        return L"TWRP";
      case UniXNUActionFastboot:
        return L"Bootloader";
      case UniXNUActionShutdown:
        return L"Shutdown";
      case UniXNUActionReset:
        return L"Restart";
      default:
        return L"Action";
    }
  }

  return L"EFI Payload";
}

STATIC
VOID
DrawProgressSection (
  IN UNIXNU_UI      *Ui,
  IN UNIXNU_CONFIG  *Config,
  IN CARD_RECT      *Rect,
  IN BOOLEAN        Selected
  )
{
  INT32   BarX = Rect->X + 208;
  INT32   BarY = Rect->Y + 252;
  INT32   BarW = Rect->W - 252;
  INT32   BarH = 16;
  INT32   FillW;
  RGBA    TrackBg  = { 30, 46, 69, 220 };
  RGBA    Zero     = { 0, 0, 0, 0 };
  RGBA    FillTop  = { 56, 189, 248, 255 };
  RGBA    FillBot  = { 14, 165, 233, 255 };
  RGBA    TextCol  = Selected ? (RGBA){ 125, 211, 252, 255 } : (RGBA){ 130, 148, 174, 255 };
  CHAR16  Status[96];

  (VOID)Config;

  DrawRoundRect (Ui, BarX, BarY, BarW, BarH, 8, TrackBg, TrackBg, Zero, 0);

  if (!Ui->TimerPaused && (Ui->TimerTotalMs > 0) && (Ui->TimerRemainMs > 0)) {
    FillW = (INT32)(((UINT64)BarW * (UINT64)Ui->TimerRemainMs) / (UINT64)Ui->TimerTotalMs);
    if (FillW < 16) {
      FillW = 16;
    }

    DrawRoundRect (Ui, BarX, BarY, FillW, BarH, 8, FillTop, FillBot, Zero, 0);
    UnicodeSPrint (
      Status,
      sizeof (Status),
      L"Auto-boot in %us  (Vol +/- to pause)",
      (UINT32)((Ui->TimerRemainMs + 999) / 1000)
      );
  } else if (Ui->TimerPaused) {
    UnicodeSPrint (Status, sizeof (Status), L"Paused  -  Press Power to boot");
  } else {
    UnicodeSPrint (Status, sizeof (Status), L"Press Power to boot");
  }

  DrawAaText (Ui, &mFontSmall, BarX, BarY + 30, Status, TextCol, BarW);
}

BOOLEAN
UniXNUModernUiInit (
  IN OUT UNIXNU_UI      *Ui,
  IN     UNIXNU_CONFIG  *Config
  )
{
  UINTN  Pixels;

  (VOID)Config;
  if ((Ui->Mode != UniXNUUiGraphics) || !Ui->Portrait || (Ui->Width < 720) || (Ui->Height < 1280)) {
    Ui->ModernUi = FALSE;
    return FALSE;
  }

  Pixels         = (UINTN)Ui->Width * (UINTN)Ui->Height;
  Ui->BackBuffer = AllocatePool (Pixels * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL));
  Ui->BgBuffer   = AllocatePool (Pixels * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL));
  if ((Ui->BackBuffer == NULL) || (Ui->BgBuffer == NULL)) {
    if (Ui->BackBuffer != NULL) {
      FreePool (Ui->BackBuffer);
      Ui->BackBuffer = NULL;
    }

    if (Ui->BgBuffer != NULL) {
      FreePool (Ui->BgBuffer);
      Ui->BgBuffer = NULL;
    }

    Ui->ModernUi = FALSE;
    return FALSE;
  }

  BakeBackground (Ui);
  Ui->ModernUi = TRUE;
  return TRUE;
}

VOID
UniXNUModernUiDrawFrame (
  IN UNIXNU_UI      *Ui,
  IN UNIXNU_CONFIG  *Config
  )
{
  INT32   Cx      = (INT32)Ui->Width / 2;
  RGBA    White   = { 244, 248, 255, 255 };
  RGBA    SubCol  = { 142, 160, 186, 255 };
  RGBA    DimCol  = { 94, 112, 138, 255 };
  RGBA    Cyan    = { 56, 189, 248, 230 };
  RGBA    Zero    = { 0, 0, 0, 0 };
  RGBA    PillTop = { 22, 33, 52, 200 };
  RGBA    PillBot = { 16, 24, 39, 210 };
  RGBA    PillBrd = { 54, 72, 102, 180 };
  CHAR16  Footer[128];

  CopyMem (
    Ui->BackBuffer,
    Ui->BgBuffer,
    (UINTN)Ui->Width * (UINTN)Ui->Height * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL)
    );

  //
  // Header: Logo + "UniXNU" + subtitle + accent hairline (safe from punch-hole).
  //
  DrawRgbaIcon (Ui, &mIconLogo, Cx - mIconLogo.W / 2, 164);
  DrawAaTextCentered (Ui, &mFontHero, Cx, 344, Config->Title, White, (INT32)Ui->Width - 100);
  DrawAaTextCentered (Ui, &mFontSub, Cx, 466, L"Multi-OS Boot Manager  |  Mi 10 Pro", SubCol, (INT32)Ui->Width - 100);
  DrawRoundRect (Ui, Cx - 88, 540, 176, 5, 2, Cyan, Cyan, Zero, 0);

  //
  // Bottom key hint pill + build metadata (safe from rounded screen corners).
  //
  {
    INT32  PillW = MIN ((INT32)Ui->Width - 116, 900);
    INT32  PillH = 88;
    INT32  PillY = (INT32)Ui->Height - 360;

    DrawRoundRect (Ui, Cx - PillW / 2, PillY, PillW, PillH, 44, PillTop, PillBot, PillBrd, 2);
    DrawAaTextCentered (Ui, &mFontSub, Cx, PillY + 22, L"Vol +/- : Select     Power : Confirm", White, PillW - 36);

    UnicodeSPrint (
      Footer,
      sizeof (Footer),
      L"UniXNU v2.0   |   SM8250 %ux%u   |   Dual-Boot",
      Ui->Width,
      Ui->Height
      );
    DrawAaTextCentered (Ui, &mFontSmall, Cx, PillY + 122, Footer, DimCol, (INT32)Ui->Width - 100);
  }

  //
  // Error or Notice banner if any.
  //
  if ((Config->Error[0] != '\0') || (Ui->Notice[0] != L'\0')) {
    CHAR16  Msg[160];
    RGBA    ErrTop = { 62, 22, 30, 220 };
    RGBA    ErrBot = { 46, 16, 24, 230 };
    RGBA    ErrBrd = { 248, 113, 113, 220 };
    RGBA    ErrTxt = { 254, 202, 202, 255 };
    INT32   BoxW   = (INT32)Ui->Width - 132;

    if (Ui->Notice[0] != L'\0') {
      UnicodeSPrint (Msg, sizeof (Msg), L"%s", Ui->Notice);
    } else {
      UnicodeSPrint (Msg, sizeof (Msg), L"Config: %a", Config->Error);
    }

    DrawRoundRect (Ui, 66, 1814, BoxW, 84, 28, ErrTop, ErrBot, ErrBrd, 2);
    DrawAaTextCentered (Ui, &mFontSmall, Cx, 1838, Msg, ErrTxt, BoxW - 48);
  }

  Ui->VisibleRows   = Config->EntryCount;
  Ui->ContentTop    = 520;
  Ui->ContentBottom = (Ui->Height > 320) ? (Ui->Height - 320) : Ui->Height;

  BlitRegion (Ui, 0, 0, (INT32)Ui->Width, (INT32)Ui->Height);
}

VOID
UniXNUModernUiDrawEntry (
  IN UNIXNU_UI      *Ui,
  IN UNIXNU_CONFIG  *Config,
  IN UINTN          Index,
  IN BOOLEAN        Selected
  )
{
  UNIXNU_ENTRY             *Entry;
  CARD_RECT                Rect;
  CONST UNIXNU_RGBA_ICON   *Icon;
  UINT8                    Ar;
  UINT8                    Ag;
  UINT8                    Ab;
  RGBA                     FillTop;
  RGBA                     FillBot;
  RGBA                     Border;
  RGBA                     TitleCol = { 245, 249, 255, 255 };
  RGBA                     SubCol   = Selected ? (RGBA){ 186, 206, 230, 255 } : (RGBA){ 130, 148, 174, 255 };
  INT32                    HaloPad  = 18;

  if (Index >= Config->EntryCount) {
    return;
  }

  Entry = &Config->Entries[Index];
  ComputeCardRect (Ui, Config, Index, &Rect);
  Icon = ResolveEntryIcon (Entry);
  ResolveEntryAccent (Entry, &Ar, &Ag, &Ab);

  //
  // Clear card + halo region cleanly from baked background.
  //
  RestoreBgRegion (Ui, Rect.X - HaloPad, Rect.Y - HaloPad, Rect.W + HaloPad * 2, Rect.H + HaloPad * 2);

  if (Selected) {
    DrawGlowHalo (Ui, Rect.X, Rect.Y, Rect.W, Rect.H, Rect.R, Ar, Ag, Ab);
    FillTop = (RGBA){ (UINT8)(20 + Ar / 10), (UINT8)(30 + Ag / 10), (UINT8)(48 + Ab / 9), 236 };
    FillBot = (RGBA){ 14, 22, 36, 242 };
    Border  = (RGBA){ Ar, Ag, Ab, 245 };
    DrawRoundRect (Ui, Rect.X, Rect.Y, Rect.W, Rect.H, Rect.R, FillTop, FillBot, Border, 3);
  } else {
    FillTop = (RGBA){ 22, 31, 48, 212 };
    FillBot = (RGBA){ 15, 22, 35, 224 };
    Border  = (RGBA){ 54, 69, 94, 155 };
    DrawRoundRect (Ui, Rect.X, Rect.Y, Rect.W, Rect.H, Rect.R, FillTop, FillBot, Border, 2);
  }

  if (Rect.Compact) {
    //
    // Bottom 3 square cards: centered icon + title + short tag.
    //
    INT32  CardCx = Rect.X + Rect.W / 2;

    DrawRgbaIcon (Ui, Icon, CardCx - Icon->W / 2, Rect.Y + 54);
    DrawAaTextCentered (Ui, &mFontSub, CardCx, Rect.Y + 194, Entry->Title, TitleCol, Rect.W - 20);
    DrawAaTextCentered (Ui, &mFontSmall, CardCx, Rect.Y + 258, ResolveSubtitle (Entry), SubCol, Rect.W - 20);
  } else {
    //
    // Top 2 full-width OS cards: icon on left, title + subtitle + optional DEFAULT pill & countdown bar.
    //
    INT32  IconX = Rect.X + 44;
    INT32  IconY = Rect.Y + ((Index == Config->DefaultIndex && Rect.H >= 320) ? 74 : (Rect.H - Icon->H) / 2);
    INT32  TextX = Rect.X + 208;
    INT32  MaxW  = Rect.W - 248;

    DrawRgbaIcon (Ui, Icon, IconX, IconY);
    DrawAaText (Ui, &mFontTitle, TextX, Rect.Y + ((Index == Config->DefaultIndex) ? 58 : 76), Entry->Title, TitleCol, MaxW - 184);
    DrawAaText (Ui, &mFontSub, TextX, Rect.Y + ((Index == Config->DefaultIndex) ? 146 : 162), ResolveSubtitle (Entry), SubCol, MaxW);

    if (Index == Config->DefaultIndex) {
      //
      // [DEFAULT] pill badge on top-right of default OS card.
      //
      INT32  BadgeW = 166;
      INT32  BadgeH = 48;
      INT32  BadgeX = Rect.X + Rect.W - BadgeW - 36;
      INT32  BadgeY = Rect.Y + 60;
      RGBA   BTop   = { 14, 62, 92, 220 };
      RGBA   BBot   = { 10, 44, 70, 230 };
      RGBA   BBrd   = { 56, 189, 248, 220 };
      RGBA   BTxt   = { 125, 211, 252, 255 };

      DrawRoundRect (Ui, BadgeX, BadgeY, BadgeW, BadgeH, 24, BTop, BBot, BBrd, 2);
      DrawAaTextCentered (Ui, &mFontSmall, BadgeX + BadgeW / 2, BadgeY + 7, L"DEFAULT", BTxt, BadgeW - 12);

      if (Rect.H >= 320) {
        DrawProgressSection (Ui, Config, &Rect, Selected);
      }
    }
  }

  BlitRegion (Ui, Rect.X - HaloPad, Rect.Y - HaloPad, Rect.W + HaloPad * 2, Rect.H + HaloPad * 2);
}

VOID
UniXNUModernUiDrawCountdown (
  IN UNIXNU_UI      *Ui,
  IN UNIXNU_CONFIG  *Config,
  IN UINTN          Selected
  )
{
  if (!Ui->ModernUi) {
    return;
  }

  UniXNUModernUiDrawEntry (Ui, Config, Config->DefaultIndex, Selected == Config->DefaultIndex);
}

VOID
UniXNUModernUiDrawStatus (
  IN UNIXNU_UI      *Ui,
  IN UINTN          Line,
  IN CONST CHAR16   *Text
  )
{
  //
  // Line 0 ("Booting ..." transition) renders a clean cyan status pill;
  // Line 2 (boot failure notice) renders a coral-red alert banner.
  //
  if ((Text == NULL) || (Text[0] == L'\0')) {
    return;
  }

  if ((Line == 0) && (StrnCmp (Text, L"Booting", 7) == 0)) {
    INT32  Cx      = (INT32)Ui->Width / 2;
    INT32  BoxW    = (INT32)Ui->Width - 132;
    RGBA   InfoTop = { 16, 46, 72, 232 };
    RGBA   InfoBot = { 12, 34, 56, 238 };
    RGBA   InfoBrd = { 56, 189, 248, 240 };
    RGBA   InfoTxt = { 224, 242, 254, 255 };

    RestoreBgRegion (Ui, 66, 1814, BoxW, 84);
    DrawRoundRect (Ui, 66, 1814, BoxW, 84, 28, InfoTop, InfoBot, InfoBrd, 2);
    DrawAaTextCentered (Ui, &mFontSub, Cx, 1834, Text, InfoTxt, BoxW - 48);
    BlitRegion (Ui, 66, 1814, BoxW, 84);
    return;
  }

  if (Line == 2) {
    INT32  Cx     = (INT32)Ui->Width / 2;
    INT32  BoxW   = (INT32)Ui->Width - 132;
    RGBA   ErrTop = { 62, 22, 30, 220 };
    RGBA   ErrBot = { 46, 16, 24, 230 };
    RGBA   ErrBrd = { 248, 113, 113, 220 };
    RGBA   ErrTxt = { 254, 202, 202, 255 };

    RestoreBgRegion (Ui, 66, 1814, BoxW, 84);
    DrawRoundRect (Ui, 66, 1814, BoxW, 84, 28, ErrTop, ErrBot, ErrBrd, 2);
    DrawAaTextCentered (Ui, &mFontSmall, Cx, 1838, Text, ErrTxt, BoxW - 48);
    BlitRegion (Ui, 66, 1814, BoxW, 84);
  }
}
