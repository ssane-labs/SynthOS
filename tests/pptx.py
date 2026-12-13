# A small PowerPoint file for the Reader tests: the presentation lists slide2.xml before slide1.xml (as after moving
# a slide), slide1 has a picture after its blip (as PowerPoint writes it), and the master gives a dark background.
import struct, sys, zipfile, zlib

def png(w, h, rgb):
    raw = b"".join(b"\0" + bytes(rgb) * w for _ in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + \
        chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")

P = 'xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" ' \
    'xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships" ' \
    'xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"'
R = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/"

def rels(items):
    return '<?xml version="1.0"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">' + \
        "".join('<Relationship Id="%s" Type="%s%s" Target="%s"/>' % (i, R, t, g) for i, t, g in items) + "</Relationships>"

def slide(text, pic=False):
    shapes = ('<p:sp><p:nvSpPr><p:cNvPr id="2" name="T"/><p:cNvSpPr/><p:nvPr/></p:nvSpPr><p:spPr><a:xfrm>'
              '<a:off x="914400" y="914400"/><a:ext cx="6000000" cy="1000000"/></a:xfrm></p:spPr><p:txBody><a:bodyPr/>'
              '<a:p><a:r><a:rPr lang="en-US"/><a:t>%s</a:t></a:r></a:p></p:txBody></p:sp>' % text)
    if pic:
        shapes += ('<p:pic><p:nvPicPr><p:cNvPr id="3" name="P"/><p:cNvPicPr/><p:nvPr/></p:nvPicPr><p:blipFill>'
                   '<a:blip r:embed="rId2"/></p:blipFill><p:spPr><a:xfrm><a:off x="914400" y="2914400"/>'
                   '<a:ext cx="2000000" cy="1000000"/></a:xfrm></p:spPr></p:pic>')
    return '<?xml version="1.0"?><p:sld %s><p:cSld><p:spTree>%s</p:spTree></p:cSld></p:sld>' % (P, shapes)

with zipfile.ZipFile(sys.argv[1], "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr("[Content_Types].xml", '<?xml version="1.0"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"/>')
    z.writestr("ppt/presentation.xml", '<?xml version="1.0"?><p:presentation %s><p:sldIdLst><p:sldId id="256" r:id="rId3"/>'
               '<p:sldId id="257" r:id="rId2"/></p:sldIdLst><p:sldSz cx="12192000" cy="6858000"/></p:presentation>' % P)
    z.writestr("ppt/_rels/presentation.xml.rels", rels([("rId2", "slide", "slides/slide1.xml"), ("rId3", "slide", "slides/slide2.xml")]))
    z.writestr("ppt/slides/slide1.xml", slide("Apple page", True))
    z.writestr("ppt/slides/slide2.xml", slide("Banana page"))
    z.writestr("ppt/slides/_rels/slide1.xml.rels", rels([("rId1", "slideLayout", "../slideLayouts/slideLayout1.xml"),
                                                        ("rId2", "image", "../media/image1.png")]))
    z.writestr("ppt/slides/_rels/slide2.xml.rels", rels([("rId1", "slideLayout", "../slideLayouts/slideLayout1.xml")]))
    z.writestr("ppt/slideLayouts/slideLayout1.xml", '<?xml version="1.0"?><p:sldLayout %s><p:cSld><p:spTree/></p:cSld></p:sldLayout>' % P)
    z.writestr("ppt/slideLayouts/_rels/slideLayout1.xml.rels", rels([("rId1", "slideMaster", "../slideMasters/slideMaster1.xml")]))
    z.writestr("ppt/slideMasters/slideMaster1.xml", '<?xml version="1.0"?><p:sldMaster %s><p:cSld><p:bg><p:bgRef idx="1001">'
               '<a:schemeClr val="bg1"/></p:bgRef></p:bg><p:spTree/></p:cSld><p:clrMap bg1="dk1" tx1="lt1" bg2="dk2" '
               'tx2="lt2" accent1="accent1"/></p:sldMaster>' % P)
    z.writestr("ppt/slideMasters/_rels/slideMaster1.xml.rels", rels([("rId1", "theme", "../theme/theme1.xml")]))
    z.writestr("ppt/theme/theme1.xml", '<?xml version="1.0"?><a:theme %s name="T"><a:themeElements><a:clrScheme name="T">'
               '<a:dk1><a:srgbClr val="102040"/></a:dk1><a:lt1><a:srgbClr val="F0F0F0"/></a:lt1></a:clrScheme>'
               '</a:themeElements></a:theme>' % P)
    z.writestr("ppt/media/image1.png", png(4, 2, (200, 30, 30)))
