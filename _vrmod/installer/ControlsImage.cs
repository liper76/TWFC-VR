// Draws the controller layout diagrams (controls_en.png, controls_ru.png): Cybertronian dark-slate cards,
// callout arrows over a clean Quest 3 Touch Plus render, and a 3-column quick reference bar at the bottom.
// Built and run by build_installer.bat.
// Usage: ControlsImage.exe <output folder> <controllers photo>
using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.Drawing.Text;
using System.IO;

static class ControlsImage
{
    const int W = 1920, H = 1180;
    static readonly Color PanelBg = Color.FromArgb(24, 31, 44);
    static readonly Color PanelBorder = Color.FromArgb(50, 68, 92);
    static readonly Color Text1 = Color.FromArgb(242, 246, 252);
    static readonly Color Text2 = Color.FromArgb(176, 190, 210);
    static readonly Color LeftC = Color.FromArgb(56, 212, 255);    // Cybertronian cyan
    static readonly Color RightC = Color.FromArgb(255, 162, 64);   // Energon amber
    static readonly Color AccC = Color.FromArgb(110, 232, 200);    // Mint accent for bottom cards

    // Cropped region of controllers_photo.png (1376x768) containing both controllers cleanly centered
    static readonly RectangleF Src = new RectangleF(310, 85, 756, 610);
    const float Scale = 1.15f, DstX = 526, DstY = 122;

    class Callout {
        public string Title, Desc;
        public PointF Target;
        public PointF[] CustomKnee;   // optional intermediate points between card anchor and arrow tip
        public Callout(string t, string d, PointF p, params PointF[] knees) {
            Title = t; Desc = d; Target = p; CustomKnee = knees;
        }
    }

    static PointF M(float x, float y)
    {
        return new PointF(DstX + (x - Src.X) * Scale, DstY + (y - Src.Y) * Scale);
    }

    static GraphicsPath RoundedRect(RectangleF r, float rad)
    {
        var gp = new GraphicsPath();
        float d = rad * 2f;
        gp.AddArc(r.X, r.Y, d, d, 180, 90);
        gp.AddArc(r.Right - d, r.Y, d, d, 270, 90);
        gp.AddArc(r.Right - d, r.Bottom - d, d, d, 0, 90);
        gp.AddArc(r.X, r.Bottom - d, d, d, 90, 90);
        gp.CloseFigure();
        return gp;
    }

    static void Main(string[] args)
    {
        string dir = args[0];
        Directory.CreateDirectory(dir);
        using (var photo = new Bitmap(args[1])) {
            Color bg = photo.GetPixel(8, 8);
            Draw(Path.Combine(dir, "controls_en.png"), photo, bg, false);
            Draw(Path.Combine(dir, "controls_ru.png"), photo, bg, true);
        }
    }

    static void Draw(string file, Image photo, Color bg, bool ru)
    {
        Func<string, string, string> T = (en, r) => ru ? r : en;
        using (var bmp = new Bitmap(W, H))
        using (var g = Graphics.FromImage(bmp)) {
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.TextRenderingHint = TextRenderingHint.AntiAliasGridFit;
            g.InterpolationMode = InterpolationMode.HighQualityBicubic;
            g.PixelOffsetMode = PixelOffsetMode.HighQuality;
            g.Clear(bg);

            RectangleF dstRect = new RectangleF(DstX, DstY, Src.Width * Scale, Src.Height * Scale);
            g.DrawImage(photo, dstRect, Src, GraphicsUnit.Pixel);

            using (var ft = new Font("Segoe UI", 34, FontStyle.Bold, GraphicsUnit.Pixel))
            using (var fs = new Font("Segoe UI", 18, FontStyle.Regular, GraphicsUnit.Pixel))
            using (var b1 = new SolidBrush(Text1))
            using (var b2 = new SolidBrush(Text2))
            using (var accPen = new Pen(LeftC, 3)) {
                g.DrawLine(accPen, 36, 30, 36, 94);
                g.DrawString(
                    T("Transformers: War for Cybertron VR  \u2014  Controls & Bindings",
                      "Transformers: War for Cybertron VR  \u2014  \u0423\u043f\u0440\u0430\u0432\u043b\u0435\u043d\u0438\u0435 \u0438 \u0431\u0438\u043d\u0434\u044b"),
                    ft, b1, 52, 24);
                g.DrawString(
                    T("Shown on Meta Quest 3 Touch Plus controllers (Index / Rift / Pico / WMR work identically). Supports Campaign, Co-op, Escalation & MP.",
                      "\u041f\u043e\u043a\u0430\u0437\u0430\u043d\u043e \u043d\u0430 Meta Quest 3 Touch Plus (Index, Rift, Pico, WMR \u0440\u0430\u0431\u043e\u0442\u0430\u044e\u0442 \u0430\u043d\u0430\u043b\u043e\u0433\u0438\u0447\u043d\u043e). \u041f\u043e\u0434\u0434\u0435\u0440\u0436\u043a\u0430 \u041a\u0430\u043c\u043f\u0430\u043d\u0438\u0438, \u041a\u043e\u043e\u043f\u0430, Escalation \u0438 \u041c\u041f."),
                    fs, b2, 54, 70);
            }

            // Left controller callouts (6 cards on left column, x = 36..492)
            var left = new[] {
                new Callout(
                    "Y",
                    T("Throw grenade (game B) / Jet descend.\nHold 0.6s in cutscenes: Skip Bink video.",
                      "\u0411\u0440\u043e\u0441\u043e\u043a \u0433\u0440\u0430\u043d\u0430\u0442\u044b (B \u0438\u0433\u0440\u044b) / \u0441\u043f\u0443\u0441\u043a (\u0441\u0430\u043c\u043e\u043b\u0451\u0442).\n\u0414\u0435\u0440\u0436. 0.6\u0441 \u0432 \u0440\u043e\u043b\u0438\u043a\u0430\u0445: \u043f\u0440\u043e\u043f\u0443\u0441\u043a \u0432\u0438\u0434\u0435\u043e."),
                    M(518, 222), M(518, 128)),
                new Callout(
                    T("Left Stick (L3)", "\u041b\u0435\u0432\u044b\u0439 \u0441\u0442\u0438\u043a (L3)"),
                    T("Move (head/hand dir) | Double-flick: Sprint.\nClick L3: Transform (Robot <-> Vehicle).",
                      "\u0425\u043e\u0434\u044c\u0431\u0430 (\u0433\u043e\u043b\u043e\u0432\u0430/\u0440\u0443\u043a\u0430) | 2x \u0442\u043e\u043b\u0447\u043e\u043a: \u0431\u0435\u0433.\n\u041a\u043b\u0438\u043a L3: \u0442\u0440\u0430\u043d\u0441\u0444\u043e\u0440\u043c\u0430\u0446\u0438\u044f (\u0440\u043e\u0431\u043e\u0442 <-> \u0442\u0435\u0445\u043d\u0438\u043a\u0430)."),
                    M(430, 212)),
                new Callout(
                    T("Menu", "\u041c\u0435\u043d\u044e (\u2261)"),
                    T("Tap: Pause | Hold 0.6s (menu): Back.\nMenu+A (or hold 1.5s): VR Settings & Online.",
                      "\u041a\u043e\u0440\u043e\u0442\u043a\u043e: \u043f\u0430\u0443\u0437\u0430 | \u0414\u0435\u0440\u0436. 0.6\u0441 (\u043c\u0435\u043d\u044e): \u043d\u0430\u0437\u0430\u0434.\nMenu+A (\u0438\u043b\u0438 1.5\u0441): \u041d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 VR \u0438 \u0421\u0435\u0442\u044c."),
                    M(400, 294)),
                new Callout(
                    "X",
                    T("Reload / Use / Pick up weapon.\nDismount turret.",
                      "\u041f\u0435\u0440\u0435\u0437\u0430\u0440\u044f\u0434\u043a\u0430 / \u0438\u0441\u043f\u043e\u043b\u044c\u0437\u043e\u0432\u0430\u0442\u044c / \u043f\u043e\u0434\u043e\u0431\u0440\u0430\u0442\u044c.\n\u0421\u043b\u0435\u0437\u0442\u044c \u0441 \u0442\u0443\u0440\u0435\u043b\u0438."),
                    M(472, 272), M(472, 345)),
                new Callout(
                    T("Left Grip", "\u041b\u0435\u0432\u044b\u0439 \u0433\u0440\u0438\u043f"),
                    T("Foregrip (2-hand) / Wall climb & fling.\nGravity pull / Grab & throw props / Use.",
                      "\u0426\u0435\u0432\u044c\u0451 / \u043b\u0430\u0437\u0430\u043d\u0438\u0435 \u0438 \u043e\u0442\u0441\u043a\u043e\u043a \u043e\u0442 \u0441\u0442\u0435\u043d.\n\u041f\u0440\u0438\u0442\u044f\u0433\u0438\u0432\u0430\u043d\u0438\u0435 / \u0431\u0440\u043e\u0441\u043e\u043a / \u0438\u0441\u043f\u043e\u043b\u044c\u0437\u043e\u0432\u0430\u0442\u044c (X)."),
                    M(498, 434)),
                new Callout(
                    T("Left Trigger (LT)", "\u041b\u0435\u0432\u044b\u0439 \u043a\u0443\u0440\u043e\u043a (LT)"),
                    T("Fine aim (ADS) / Weapon alt-fire.\nVehicle Boost / Arm held grenade.",
                      "\u0422\u043e\u0447\u043d\u044b\u0439 \u043f\u0440\u0438\u0446\u0435\u043b (ADS) / \u0430\u043b\u044c\u0442. \u043e\u0433\u043e\u043d\u044c.\n\u0424\u043e\u0440\u0441\u0430\u0436 \u0442\u0435\u0445\u043d\u0438\u043a\u0438 / \u0432\u0437\u0432\u043e\u0434 \u0433\u0440\u0430\u043d\u0430\u0442\u044b \u0432 \u0440\u0443\u043a\u0435."),
                    M(638, 275), M(638, 690)),
            };

            // Right controller callouts (5 cards on right column, x = 1428..1884)
            var right = new[] {
                new Callout(
                    "B",
                    T("Tap: Main ability (RB) / Vehicle special.\nHold 0.35s: Holo Weapon Wheel (Robot & Vehicle).",
                      "\u041a\u043e\u0440\u043e\u0442\u043a\u043e: \u0433\u043b\u0430\u0432\u043d\u0430\u044f \u0430\u0431\u0438\u043b\u043a\u0430 (RB) / \u0441\u043f\u0435\u0446\u043c\u0430\u043d\u0451\u0432\u0440.\n\u0414\u0435\u0440\u0436. 0.35\u0441: \u0433\u043e\u043b\u043e-\u043a\u043e\u043b\u0435\u0441\u043e \u043e\u0440\u0443\u0436\u0438\u044f (\u0440\u043e\u0431\u043e\u0442/\u0442\u0435\u0445\u043d.)."),
                    M(856, 222), M(856, 128)),
                new Callout(
                    T("Right Stick (R3)", "\u041f\u0440\u0430\u0432\u044b\u0439 \u0441\u0442\u0438\u043a (R3)"),
                    T("Turn | Up/Down: Crouch / Jet alt / Car weapon.\nClick R3 (hold): Second ability (LB).",
                      "\u041f\u043e\u0432\u043e\u0440\u043e\u0442 | \u0412\u0432\u0435\u0440\u0445/\u0432\u043d\u0438\u0437: \u043f\u0440\u0438\u0441\u0435\u0434 / \u0432\u044b\u0441\u043e\u0442\u0430 / \u043f\u0443\u0448\u043a\u0430.\n\u041a\u043b\u0438\u043a R3 (\u0434\u0435\u0440\u0436.): \u0432\u0442\u043e\u0440\u0430\u044f \u0430\u0431\u0438\u043b\u043a\u0430 (LB)."),
                    M(946, 212)),
                new Callout(
                    "A",
                    T("Jump / Jet ascend.\nConfirm selection in Menus & VR Settings.",
                      "\u041f\u0440\u044b\u0436\u043e\u043a / \u043d\u0430\u0431\u043e\u0440 \u0432\u044b\u0441\u043e\u0442\u044b (\u0441\u0430\u043c\u043e\u043b\u0451\u0442).\n\u041f\u043e\u0434\u0442\u0432\u0435\u0440\u0436\u0434\u0435\u043d\u0438\u0435 \u0432 \u043c\u0435\u043d\u044e \u0438 \u043d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0430\u0445 VR."),
                    M(904, 272), M(904, 345)),
                new Callout(
                    T("Right Grip", "\u041f\u0440\u0430\u0432\u044b\u0439 \u0433\u0440\u0438\u043f"),
                    T("Grab grenade/item from wrist dock / Wall climb.\nEmpty hand: Pull, grab/throw props, turret, Use.",
                      "\u0412\u0437\u044f\u0442\u044c \u0433\u0440\u0430\u043d\u0430\u0442\u0443/\u043f\u0440\u0435\u0434\u043c\u0435\u0442 \u0441 \u0437\u0430\u043f\u044f\u0441\u0442\u044c\u044f / \u043b\u0430\u0437\u0430\u043d\u0438\u0435.\n\u041f\u0443\u0441\u0442\u0430\u044f \u0440\u0443\u043a\u0430: \u043f\u0440\u0438\u0442\u044f\u0433., \u0431\u0440\u043e\u0441\u043e\u043a, \u0442\u0443\u0440\u0435\u043b\u044c, X."),
                    M(878, 434)),
                new Callout(
                    T("Right Trigger (RT)", "\u041f\u0440\u0430\u0432\u044b\u0439 \u043a\u0443\u0440\u043e\u043a (RT)"),
                    T("Fire weapon (controller aim) | Menu Laser Click.\nArm grenade (when held in right hand).",
                      "\u041e\u0433\u043e\u043d\u044c (\u043f\u043e \u043a\u043e\u043d\u0442\u0440\u043e\u043b\u043b\u0435\u0440\u0443) | \u041a\u043b\u0438\u043a \u043b\u0430\u0437\u0435\u0440\u043e\u043c.\n\u0412\u0437\u0432\u043e\u0434 \u0433\u0440\u0430\u043d\u0430\u0442\u044b (\u0435\u0441\u043b\u0438 \u0432 \u043f\u0440\u0430\u0432\u043e\u0439 \u0440\u0443\u043a\u0435)."),
                    M(738, 275), M(738, 690)),
            };

            DrawColumn(g, left, LeftC, false, 114, 116);
            DrawColumn(g, right, RightC, true, 120, 140);
            DrawBottomCards(g, ru);

            bmp.Save(file, ImageFormat.Png);
        }
    }

    static void DrawColumn(Graphics g, Callout[] items, Color col, bool right, float topY, float stepY)
    {
        const float boxW = 456;
        float boxH = stepY - 12;
        float x = right ? W - 36 - boxW : 36;

        using (var ft = new Font("Segoe UI", 21, FontStyle.Bold, GraphicsUnit.Pixel))
        using (var fd = new Font("Segoe UI", 15, FontStyle.Regular, GraphicsUnit.Pixel))
        using (var cardBrush = new SolidBrush(PanelBg))
        using (var borderPen = new Pen(PanelBorder, 1.5f))
        using (var accBrush = new SolidBrush(col))
        using (var bodyBrush = new SolidBrush(Text1))
        using (var darkPen = new Pen(Color.FromArgb(200, 10, 14, 22), 7))
        using (var linePen = new Pen(col, 3))
        using (var arrowPen = new Pen(col, 3)) {
            arrowPen.CustomEndCap = new AdjustableArrowCap(5, 6);
            darkPen.StartCap = darkPen.EndCap = LineCap.Round;
            linePen.StartCap = linePen.EndCap = LineCap.Round;

            for (int i = 0; i < items.Length; i++) {
                float y = topY + i * stepY;
                var card = new RectangleF(x, y, boxW, boxH);
                using (var gp = RoundedRect(card, 10)) {
                    g.FillPath(cardBrush, gp);
                    g.DrawPath(borderPen, gp);
                }
                float barX = right ? x + 2 : x + boxW - 6;
                using (var barGp = RoundedRect(new RectangleF(barX, y + 8, 4, boxH - 16), 2))
                    g.FillPath(accBrush, barGp);

                var tx = x + 16;
                var tw = boxW - 32;
                g.DrawString(items[i].Title, ft, accBrush, new RectangleF(tx, y + 10, tw, 28));
                g.DrawString(items[i].Desc, fd, bodyBrush, new RectangleF(tx, y + 40, tw, boxH - 46));

                PointF anchor = new PointF(right ? x - 2 : x + boxW + 2, y + boxH * 0.5f);
                PointF t = items[i].Target;
                var pts = new System.Collections.Generic.List<PointF> { anchor };
                if (items[i].CustomKnee != null && items[i].CustomKnee.Length > 0) {
                    PointF k0 = items[i].CustomKnee[0];
                    if (Math.Abs(k0.Y - anchor.Y) > 6 && Math.Abs(k0.X - anchor.X) > 30) {
                        pts.Add(new PointF(anchor.X + (right ? -28 : 28), anchor.Y));
                    }
                    pts.AddRange(items[i].CustomKnee);
                } else {
                    pts.Add(new PointF(anchor.X + (right ? -34 : 34), anchor.Y));
                }
                PointF prev = pts[pts.Count - 1];
                float dx = t.X - prev.X, dy = t.Y - prev.Y, len = (float)Math.Sqrt(dx * dx + dy * dy);
                float backoff = 20f;
                PointF end = (len > backoff + 4f) ? new PointF(t.X - dx / len * backoff, t.Y - dy / len * backoff) : t;
                pts.Add(end);

                PointF[] arr = pts.ToArray();
                g.DrawLines(darkPen, arr);
                if (arr.Length > 2) {
                    var bodyPts = new PointF[arr.Length - 1];
                    Array.Copy(arr, bodyPts, arr.Length - 1);
                    g.DrawLines(linePen, bodyPts);
                }
                g.DrawLine(arrowPen, arr[arr.Length - 2], arr[arr.Length - 1]);
                g.FillEllipse(accBrush, anchor.X - 5, anchor.Y - 5, 10, 10);
            }
        }
    }

    static void DrawBottomCards(Graphics g, bool ru)
    {
        Func<string, string, string> T = (en, r) => ru ? r : en;
        string[] titles = {
            T("Physical Gestures & Combat", "\u0416\u0435\u0441\u0442\u044b \u0438 \u0431\u043b\u0438\u0436\u043d\u0438\u0439 \u0431\u043e\u0439"),
            T("Vehicles, Flyers & Climbing", "\u0422\u0440\u0430\u043d\u0441\u043f\u043e\u0440\u0442, \u043f\u043e\u043b\u0451\u0442 \u0438 \u043b\u0430\u0437\u0430\u043d\u0438\u0435"),
            T("Menus, Calibration & Multiplayer", "\u041c\u0435\u043d\u044e, \u043a\u0430\u043b\u0438\u0431\u0440\u043e\u0432\u043a\u0430 \u0438 \u043c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440"),
        };
        string[] bodies = {
            T("\u2022 Melee Swing: Strike enemies & smash crates (empty or gun hand).\n" +
              "\u2022 Left-Wrist Dock: Grenades & pickups; grip + trigger to arm & throw.\n" +
              "\u2022 Two-Hand & ADS: Left grip on foregrip; raise to eyes for zoom.\n" +
              "\u2022 Gravity Pull & Props: Point free hand + grip to pull or throw.",
              "\u2022 \u0411\u043b\u0438\u0436\u043d\u0438\u0439 \u0431\u043e\u0439: \u0431\u0435\u0439\u0442\u0435 \u0432\u0440\u0430\u0433\u043e\u0432 \u0438 \u044f\u0449\u0438\u043a\u0438 \u043f\u0443\u0441\u0442\u043e\u0439 \u0438\u043b\u0438 \u0432\u043e\u043e\u0440\u0443\u0436\u0451\u043d\u043d\u043e\u0439 \u0440\u0443\u043a\u043e\u0439.\n" +
              "\u2022 \u041f\u0430\u043d\u0435\u043b\u044c \u043d\u0430 \u0437\u0430\u043f\u044f\u0441\u0442\u044c\u0435: \u0433\u0440\u0430\u043d\u0430\u0442\u044b \u0438 \u043f\u0440\u0435\u0434\u043c\u0435\u0442\u044b; \u0445\u0432\u0430\u0442 + \u043a\u0443\u0440\u043e\u043a \u0438 \u0431\u0440\u043e\u0441\u043e\u043a.\n" +
              "\u2022 \u0414\u0432\u0443\u0440\u0443\u0447\u043d\u044b\u0439 \u0445\u0432\u0430\u0442 \u0438 ADS: \u043b\u0435\u0432\u044b\u0439 \u0433\u0440\u0438\u043f \u0437\u0430 \u0446\u0435\u0432\u044c\u0451; \u043f\u043e\u0434\u044a\u0451\u043c \u043a \u0433\u043b\u0430\u0437\u0430\u043c = \u0437\u0443\u043c.\n" +
              "\u2022 \u041f\u0440\u0438\u0442\u044f\u0433\u0438\u0432\u0430\u043d\u0438\u0435 \u0438 \u0431\u0440\u043e\u0441\u043a\u0438: \u043d\u0430\u0432\u0435\u0434\u0438\u0442\u0435 \u0441\u0432\u043e\u0431\u043e\u0434\u043d\u0443\u044e \u0440\u0443\u043a\u0443 + \u0433\u0440\u0438\u043f."),
            T("\u2022 Wall Climbing (SP & MP): Grip walls, pull up (leg-tuck) or fling off.\n" +
              "\u2022 Transform Gesture: Squeeze both grips at chest & spread (or L3).\n" +
              "\u2022 Vehicles & Jets: Cockpit view | LT Boost | Hold B = Vehicle Wheel.\n" +
              "\u2022 Jet Flight: Right Stick Up/Down = Altitude; wheel picks MG/Rockets.",
              "\u2022 \u041b\u0430\u0437\u0430\u043d\u0438\u0435 (SP \u0438 MP): \u0445\u0432\u0430\u0442 \u0437\u0430 \u0441\u0442\u0435\u043d\u044b, \u043f\u043e\u0434\u0433\u0438\u0431 \u043d\u043e\u0433 \u0438 \u043e\u0442\u043a\u0438\u0434\u044b\u0432\u0430\u043d\u0438\u0435 \u0432\u0437\u043c\u0430\u0445\u043e\u043c.\n" +
              "\u2022 \u0416\u0435\u0441\u0442 \u0442\u0440\u0430\u043d\u0441\u0444\u043e\u0440\u043c\u0430\u0446\u0438\u0438: \u0441\u0436\u0430\u0442\u044c \u043e\u0431\u0430 \u0433\u0440\u0438\u043f\u0430 \u0443 \u0433\u0440\u0443\u0434\u0438 \u0438 \u0440\u0430\u0437\u0432\u0435\u0441\u0442\u0438 (\u0438\u043b\u0438 L3).\n" +
              "\u2022 \u0422\u0435\u0445\u043d\u0438\u043a\u0430 \u0438 \u0441\u0430\u043c\u043e\u043b\u0451\u0442\u044b: \u0432\u0438\u0434 \u0438\u0437 \u043a\u0430\u0431\u0438\u043d\u044b | LT \u0444\u043e\u0440\u0441\u0430\u0436 | \u0414\u0435\u0440\u0436. B = \u043a\u043e\u043b\u0435\u0441\u043e.\n" +
              "\u2022 \u041f\u043e\u043b\u0451\u0442: \u043f\u0440\u0430\u0432\u044b\u0439 \u0441\u0442\u0438\u043a \u0432\u0432\u0435\u0440\u0445/\u0432\u043d\u0438\u0437 = \u0432\u044b\u0441\u043e\u0442\u0430; \u043a\u043e\u043b\u0435\u0441\u043e \u043c\u0435\u043d\u044f\u0435\u0442 \u043f\u0443\u043b\u0435\u043c\u0451\u0442 \u0438 \u0440\u0430\u043a\u0435\u0442\u044b."),
            T("\u2022 VR Settings: Menu+A, hold Menu 1.5s, hold L3+R3 0.8s, F2, or bar.\n" +
              "\u2022 Calibration: T-Pose auto-fit + per-weapon grip setup in VR menu.\n" +
              "\u2022 360\u00b0 VR Menu Room: Laser-click RT | R-Stick scroll | A/B/X/Y skip.\n" +
              "\u2022 Online (10 WFC Modes): Co-op, Escalation & PvP (Spacewar 480 / LAN).",
              "\u2022 \u041d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 VR: Menu+A, \u0434\u0435\u0440\u0436. Menu 1.5\u0441, L3+R3 0.8\u0441, F2 \u0438\u043b\u0438 \u043f\u0430\u043d\u0435\u043b\u044c.\n" +
              "\u2022 \u041a\u0430\u043b\u0438\u0431\u0440\u043e\u0432\u043a\u0430: \u0430\u0432\u0442\u043e-\u043f\u043e\u0434\u0433\u043e\u043d\u043a\u0430 \u043f\u043e T-\u043f\u043e\u0437\u0435 \u0438 \u0440\u0435\u0434\u0430\u043a\u0442\u043e\u0440 \u0445\u0432\u0430\u0442\u0430 \u0432 \u043c\u0435\u043d\u044e.\n" +
              "\u2022 360\u00b0 VR-\u043a\u043e\u043c\u043d\u0430\u0442\u0430: \u043b\u0430\u0437\u0435\u0440 RT | \u0441\u043a\u0440\u043e\u043b\u043b \u043f\u0440\u0430\u0432. \u0441\u0442\u0438\u043a | A/B/X/Y \u043f\u0440\u043e\u043f\u0443\u0441\u043a.\n" +
              "\u2022 \u0421\u0435\u0442\u044c (10 \u0440\u0435\u0436\u0438\u043c\u043e\u0432 WFC): \u041a\u043e\u043e\u043f, Escalation \u0438 PvP (Spacewar 480 / LAN)."),
        };

        float cardW = (W - 72 - 36) / 3f;
        float topY = 852, cardH = 300;
        Color[] accents = { LeftC, RightC, AccC };
        using (var ft = new Font("Segoe UI", 21, FontStyle.Bold, GraphicsUnit.Pixel))
        using (var fb = new Font("Segoe UI", 16, FontStyle.Regular, GraphicsUnit.Pixel))
        using (var bgBrush = new SolidBrush(PanelBg))
        using (var borderPen = new Pen(PanelBorder, 1.5f))
        using (var bodyBrush = new SolidBrush(Text1)) {
            for (int i = 0; i < 3; i++) {
                float x = 36 + i * (cardW + 18);
                using (var gp = RoundedRect(new RectangleF(x, topY, cardW, cardH), 10)) {
                    g.FillPath(bgBrush, gp);
                    g.DrawPath(borderPen, gp);
                }
                using (var ab = new SolidBrush(accents[i])) {
                    using (var bar = RoundedRect(new RectangleF(x + 14, topY + 12, cardW - 28, 3), 1.5f))
                        g.FillPath(ab, bar);
                    g.DrawString(titles[i], ft, ab, new RectangleF(x + 18, topY + 24, cardW - 36, 30));
                }
                g.DrawString(bodies[i], fb, bodyBrush, new RectangleF(x + 18, topY + 62, cardW - 36, cardH - 72));
            }
        }
    }
}
