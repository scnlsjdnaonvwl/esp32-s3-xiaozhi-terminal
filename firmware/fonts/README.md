# Chinese bitmap font

WenQuanYi Bitmap Song, version 0.9.9.8, 9pt (12-pixel glyphs).
Copyright 2004-2010 WenQuanYi Project Board of Trustees and Qianqian Fang.
License: GPL v2 with font embedding exception, as stated in the BDF header.
Original BDF is retained in `source/wenquanyi_9pt.bdf`.

Upstream source: https://github.com/olikraus/u8g2/blob/master/tools/font/bdf/wenquanyi_9pt.bdf

`tools/build_chat_font.py` extracts Latin, common symbols/punctuation and the
CJK Unified Ideographs block into `main/wqy12.bin`. Each record contains a
Unicode code point, advance width and 14 rows of 12-column monochrome pixels.
The conversion does not synthesize unsupported glyphs. Unavailable characters,
including most emoji and CJK Extension A/B characters, display as a square.
