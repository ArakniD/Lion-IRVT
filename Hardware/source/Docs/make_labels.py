"""Generate printable QR serial labels for battery cells.

Layout: A4, 3 columns x 10 rows, 30 labels per sheet, 63.5 x 26.5 mm
labels (measured from the actual sheet). Each label is laid out sideways, to be read with
the label stood upright (rotated 90 degrees from the sheet):

    +----------+
    |          |
    |  (write) |
    |   mAh    |
    |----------|
    |  20Q-    |
    |  000123  |
    | +------+ |
    | |  QR  | |
    | +------+ |
    +----------+

Usage:
    py -3.10 make_labels.py 20Q --start 123 --sheets 2
    py -3.10 make_labels.py VTC5A --start 1 --outline   # alignment test

Requires: pip install reportlab
"""

import argparse

from reportlab.graphics import renderPDF
from reportlab.graphics.barcode.qr import QrCodeWidget
from reportlab.graphics.shapes import Drawing
from reportlab.lib.pagesizes import A4
from reportlab.lib.units import mm
from reportlab.pdfgen import canvas

# Label sheet geometry (A4, measured)
PAGE = A4
COLS = 3
ROWS = 10
LABEL_W = 63.5 * mm
LABEL_H = 26.68 * mm            # 26.5 nominal, +0.18 to match printed 10-row stack
PITCH_X = LABEL_W + 2.42 * mm   # 2.42 mm gap between columns
PITCH_Y = LABEL_H               # rows butt together
LEFT_MARGIN = 7.0 * mm
TOP_MARGIN = (PAGE[1] - ROWS * PITCH_Y) / 2   # rows centred vertically

LABELS_PER_SHEET = COLS * ROWS

# Extra gap between the QR code and the label's short edge (the right-hand
# end on the sheet), on top of the 2.5 mm pad. At 0 the QR printed too close
# to that edge.
QR_END_INSET = 2.0 * mm

# QR code size as a fraction of the label width, centred in that space. At
# full width (1.0) the code wrapped too far round the cell.
QR_SCALE = 2.0 / 3.0


def serial_text(cell_type, n):
    return f"{cell_type}-{n:06d}"


def draw_qr(c, data, x, y, size):
    w = QrCodeWidget(data, barLevel="M", barBorder=0)
    x0, y0, x1, y1 = w.getBounds()
    d = Drawing(size, size, transform=[size / (x1 - x0), 0, 0, size / (y1 - y0), 0, 0])
    d.add(w)
    renderPDF.draw(d, c, x, y)


def fit_font(c, text, font, size, width):
    while c.stringWidth(text, font, size) > width and size > 5:
        size -= 0.25
    return size


def draw_label(c, cell_type, n, x, y, outline):
    """Draw one label whose sheet position is (x, y, LABEL_W, LABEL_H)."""
    c.saveState()
    # Rotate so the label reads upright: reader frame is LABEL_H wide by
    # LABEL_W tall, with its bottom at the right-hand end of the label.
    c.translate(x + LABEL_W, y)
    c.rotate(90)
    w, h = LABEL_H, LABEL_W

    if outline:
        c.setLineWidth(0.25)
        c.setStrokeGray(0.75)
        c.roundRect(0, 0, w, h, 2 * mm)

    pad = 2.5 * mm
    inner = w - 2 * pad

    # Bottom: the QR code's area. Its bottom edge is the label's short side,
    # so it sits QR_END_INSET further in than the long-side pad - at just pad
    # it printed too close to that edge.
    qr_area = inner
    qr_y = pad + QR_END_INSET

    # The code itself is QR_SCALE of that area, centred in it. At the full
    # width it wrapped too far round the cell to scan.
    qr = qr_area * QR_SCALE
    qr_off = (qr_area - qr) / 2
    draw_qr(c, serial_text(cell_type, n), pad + qr_off, qr_y + qr_off, qr)

    # Above it: serial, type on one line and number on the next
    c.setFillGray(0)
    num = f"{n:06d}"
    size = min(fit_font(c, num, "Helvetica-Bold", 13, inner),
               fit_font(c, f"{cell_type}-", "Helvetica-Bold", 13, inner))
    c.setFont("Helvetica-Bold", size)
    y_num = qr_y + qr_area + 2 * mm
    y_type = y_num + size * 1.1
    c.drawCentredString(w / 2, y_num, num)
    c.drawCentredString(w / 2, y_type, f"{cell_type}-")

    # Divider, then the free area at the top for the measured capacity
    y_div = y_type + size + 1.5 * mm
    c.setLineWidth(0.4)
    c.setStrokeGray(0.5)
    c.line(pad, y_div, w - pad, y_div)
    c.setFont("Helvetica", 7)
    c.drawRightString(w - pad, y_div + 1.5 * mm, "mAh")

    c.restoreState()


def main():
    p = argparse.ArgumentParser(description="Generate A4 3x10 QR serial label sheets as PDF.")
    p.add_argument("type", help="battery type prefix, e.g. 20Q, VTC5A, 25R")
    p.add_argument("--start", type=int, default=1, help="first serial number (default 1)")
    p.add_argument("--sheets", type=int, default=1, help="number of sheets (default 1)")
    p.add_argument("-o", "--output", help="output PDF (default <type>-<first>_to_<last>.pdf)")
    p.add_argument("--outline", action="store_true", help="draw label outlines for alignment checks")
    p.add_argument("--dx", type=float, default=0.0, help="shift everything right by N mm (printer offset)")
    p.add_argument("--dy", type=float, default=0.0, help="shift everything down by N mm (printer offset)")
    args = p.parse_args()

    count = args.sheets * LABELS_PER_SHEET
    last = args.start + count - 1
    if args.start < 0 or last > 999999:
        p.error(f"serial range {args.start}..{last} does not fit in 6 digits")

    out = args.output or f"{serial_text(args.type, args.start)}_to_{last:06d}.pdf"
    c = canvas.Canvas(out, pagesize=PAGE)
    c.setTitle(f"{args.type} labels {args.start:06d}-{last:06d}")
    _, page_h = PAGE

    n = args.start
    for _ in range(args.sheets):
        for row in range(ROWS):
            y = page_h - TOP_MARGIN - row * PITCH_Y - LABEL_H - args.dy * mm
            for col in range(COLS):
                x = LEFT_MARGIN + col * PITCH_X + args.dx * mm
                draw_label(c, args.type, n, x, y, args.outline)
                n += 1
        c.showPage()
    c.save()
    print(f"Wrote {out}: {args.sheets} sheet(s), {serial_text(args.type, args.start)} .. {serial_text(args.type, last)}")


if __name__ == "__main__":
    main()
