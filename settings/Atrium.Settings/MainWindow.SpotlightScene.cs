using System.Numerics;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Windows.Foundation;

namespace Atrium.Settings;

// Spotlight's preview (ui/spotlight.cpp, drawn smaller): its field of glass a fifth of the way down the
// screen, a few letters typed, and the results below in their sections, the first one picked.
public sealed partial class MainWindow
{
    private sealed class SpotlightScene : ModuleScene
    {
        private const double CW = 520, FieldH = 46, RowH = 30, HeaderH = 22, ListPad = 5, IconPx = 20, Radius0 = 18;
        // What the preview finds: a section's header (Glyph null) or a row.
        private static readonly (string Text, string? Detail, string? Glyph, uint Top, uint Bottom)[] Lines =
        [
            ("Top Hit", null, null, 0, 0),
            ("Calculator", null, "\uE8EF", 0x8E9AAF, 0x4A5568),
            ("Applications", null, null, 0, 0),
            ("Calendar", null, "\uE787", 0xFF7A70, 0xE5383B),
            ("Camera", null, "\uE722", 0x9DA6B5, 0x515A68),
            ("Documents", null, null, 0, 0),
            ("Calendar 2026.xlsx", "Documents", "\uE8A5", 0x7CDB8A, 0x30B158),
            ("Camera roll notes.docx", "Documents|Projects", "\uE8A5", 0x6AAEFF, 0x2D6BEA),
        ];

        private readonly PanelInk _ink = new();
        private readonly TextBlock _glyph, _typed;
        private readonly Border _caret = new() { IsHitTestVisible = false };
        private readonly Border _divider = new() { IsHitTestVisible = false };
        private readonly Border _pick;
        private readonly Grid?[] _marks = new Grid?[Lines.Length];
        private readonly TextBlock?[] _details = new TextBlock?[Lines.Length];
        private readonly TextBlock[] _texts = new TextBlock[Lines.Length];

        private sealed record Frame(double Left, double Top);

        public SpotlightScene(MainWindow m, Border stage, Canvas root) : base(m, stage, root)
        {
            _glyph = Symbol("\uE721", 16, _ink.Sub);
            _typed = Words(18, _ink.Text);
            _typed.Text = "Ca";
            _pick = Plate(AccentBrush, 7);
            foreach (var e in new UIElement[] { _glyph, _typed, _caret, _divider, _pick }) Marks.Children.Add(e);
            for (int i = 0; i < Lines.Length; i++)
            {
                var line = Lines[i];
                bool header = line.Glyph == null;
                _texts[i] = Words(header ? 10.5 : 12.5, header ? _ink.Sub : _ink.Text, header);
                _texts[i].Text = Loc.T(line.Text);
                Marks.Children.Add(_texts[i]);
                if (header) continue;
                _marks[i] = DrawnIcon(line.Glyph!, line.Top, line.Bottom);
                Marks.Children.Add(_marks[i]);
                if (line.Detail == null) continue;
                _details[i] = Words(11, _ink.Sub);
                _details[i]!.Text = "\u2014 " + string.Join(" \u203A ", line.Detail.Split('|').Select(t => Loc.T(t))); // as Spotlight shows a folder
                Marks.Children.Add(_details[i]!);
            }
        }

        protected override bool IsOpen => M.CurrentSettings.Spotlight || OnMaterialPage;
        protected override MaterialSurface Surface => MaterialSurface.Spotlight;
        private static double ListH => Lines.Sum(l => l.Glyph == null ? HeaderH : RowH);
        private static double CH => FieldH + 2 * ListPad + ListH;
        protected override Size PopupSize => new(CW, CH);
        protected override Vector2 Anchor => new((float)(W / 2), (float)(H * 0.18 + FieldH * S / 2));
        protected override void Ink(int piece, bool dark) => _ink.Set(dark);

        protected override (GlassTile[] Tiles, object State) Pieces()
        {
            double w = CW * S, h = CH * S, left = (W - w) / 2, top = Math.Max(10, H * 0.14);
            return (new[] { new GlassTile(left, top, w, h, Math.Max(Radius, Radius0) * S) }, new Frame(left, top));
        }

        protected override bool Arrange(object state, double dt)
        {
            var f = (Frame)state;
            PlaceMarks(f.Left, f.Top);
            Box(_glyph, 16, 0, 22, FieldH);
            Box(_typed, 46, 0, CW - 60, FieldH);
            _caret.Background = AccentBrush;
            Put(_caret, 47 + TextWidth(_typed.Text, 18), FieldH / 2 - 10, 2, 20);
            _divider.Background = _ink.Faint;
            Put(_divider, 14, FieldH, CW - 28, 1);
            double y = FieldH + ListPad;
            bool picked = false;
            for (int i = 0; i < Lines.Length; i++)
            {
                bool header = Lines[i].Glyph == null;
                double h = header ? HeaderH : RowH;
                if (header)
                {
                    Box(_texts[i], 18, y + 4, CW - 36, h - 4);
                }
                else
                {
                    bool first = !picked;
                    picked = true;
                    if (first) Put(_pick, 7, y + 1, CW - 14, h - 2);
                    Put(_marks[i]!, 18, y + (h - IconPx) / 2, IconPx, IconPx);
                    _texts[i].Foreground = first ? WhiteInk : _ink.Text;
                    Box(_texts[i], 48, y, CW - 66, h);
                    double tw = TextWidth(_texts[i].Text, 12.5);
                    if (_details[i] is { } d)
                        Box(d, 48 + tw + 8, y, CW - 66 - tw - 8, h);
                }
                y += h;
            }
            return false;
        }
    }
}
