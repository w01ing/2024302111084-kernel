#!/usr/bin/env python3
"""Convert a Markdown study guide to a readable multi-page DOCX."""

import argparse
from html import escape
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile
import re


ROOT = Path(__file__).resolve().parent
DEFAULT_SOURCE = ROOT / "期末考试超详细文字备考版.md"
DEFAULT_OUTPUT = ROOT / "期末考试超详细文字备考版.docx"


def clean_inline(text):
    text = re.sub(r"\[([^]]+)\]\([^)]+\)", r"\1", text)
    return text


def inline_runs(text, size=21, color="202020", bold=False, font="Microsoft YaHei"):
    text = clean_inline(text)
    parts = re.split(r"(`[^`]+`|\*\*[^*]+\*\*)", text)
    result = []
    for part in parts:
        if not part:
            continue
        is_code = part.startswith("`") and part.endswith("`")
        is_bold = part.startswith("**") and part.endswith("**")
        value = part[1:-1] if is_code else part[2:-2] if is_bold else part
        use_font = "Consolas" if is_code else font
        use_color = "9C0006" if is_code else color
        props = (
            f'<w:rFonts w:ascii="{use_font}" w:eastAsia="{font}" w:hAnsi="{use_font}"/>'
            f'<w:sz w:val="{size}"/><w:szCs w:val="{size}"/><w:color w:val="{use_color}"/>'
        )
        if bold or is_bold:
            props += "<w:b/><w:bCs/>"
        result.append(f'<w:r><w:rPr>{props}</w:rPr><w:t xml:space="preserve">{escape(value)}</w:t></w:r>')
    return "".join(result)


def paragraph(text="", *, size=21, color="202020", bold=False, align="left",
              before=0, after=90, line=330, keep=False, indent=0, left=0,
              fill=None, border_left=None, page_break=False, font="Microsoft YaHei"):
    ppr = [
        f'<w:spacing w:before="{before}" w:after="{after}" w:line="{line}" w:lineRule="auto"/>',
        f'<w:jc w:val="{align}"/>',
    ]
    if keep:
        ppr.append("<w:keepNext/>")
    if indent or left:
        ppr.append(f'<w:ind w:firstLine="{indent}" w:left="{left}"/>')
    if fill:
        ppr.append(f'<w:shd w:val="clear" w:color="auto" w:fill="{fill}"/>')
    if border_left:
        ppr.append(f'<w:pBdr><w:left w:val="single" w:sz="18" w:space="8" w:color="{border_left}"/></w:pBdr>')
    if page_break:
        ppr.append("<w:pageBreakBefore/>")
    return f'<w:p><w:pPr>{"".join(ppr)}</w:pPr>{inline_runs(text, size=size, color=color, bold=bold, font=font)}</w:p>'


def code_paragraph(text):
    props = (
        '<w:pPr><w:spacing w:before="0" w:after="0" w:line="270" w:lineRule="exact"/>'
        '<w:ind w:left="180"/><w:shd w:val="clear" w:color="auto" w:fill="F3F6F8"/></w:pPr>'
    )
    run_props = '<w:rFonts w:ascii="Consolas" w:eastAsia="Microsoft YaHei" w:hAnsi="Consolas"/><w:sz w:val="18"/><w:szCs w:val="18"/><w:color w:val="17365D"/>'
    return f'<w:p>{props}<w:r><w:rPr>{run_props}</w:rPr><w:t xml:space="preserve">{escape(text or " ")}</w:t></w:r></w:p>'


def table_cell(text, width, fill="FFFFFF", bold=False):
    body = paragraph(text.strip(), size=18, bold=bold, after=25, line=260)
    return (
        '<w:tc><w:tcPr>'
        f'<w:tcW w:w="{width}" w:type="dxa"/><w:shd w:val="clear" w:color="auto" w:fill="{fill}"/>'
        '<w:vAlign w:val="top"/>'
        '<w:tcMar><w:top w:w="50" w:type="dxa"/><w:left w:w="70" w:type="dxa"/>'
        '<w:bottom w:w="50" w:type="dxa"/><w:right w:w="70" w:type="dxa"/></w:tcMar>'
        f'</w:tcPr>{body}</w:tc>'
    )


def make_table(rows):
    cols = max(len(row) for row in rows)
    total = 10466
    # Four-column review tables need most of their width for the full answer.
    # Other tables retain equal columns so this generator stays reusable.
    if cols == 4:
        widths = [1675, 4396, 2093, 2302]
    else:
        widths = [total // cols] * cols
        widths[-1] += total - sum(widths)
    grid = "".join(f'<w:gridCol w:w="{width}"/>' for width in widths)
    xml_rows = []
    for ri, row in enumerate(rows):
        cells = []
        for ci in range(cols):
            text = row[ci] if ci < len(row) else ""
            cells.append(table_cell(text, widths[ci], fill="DCE6F1" if ri == 0 else "FFFFFF", bold=ri == 0))
        header = '<w:tblHeader/>' if ri == 0 else ''
        xml_rows.append(f'<w:tr><w:trPr><w:cantSplit/>{header}</w:trPr>{"".join(cells)}</w:tr>')
    return (
        '<w:tbl><w:tblPr><w:tblW w:w="10466" w:type="dxa"/><w:tblLayout w:type="fixed"/>'
        '<w:tblBorders><w:top w:val="single" w:sz="8" w:color="7F8C8D"/>'
        '<w:left w:val="single" w:sz="8" w:color="7F8C8D"/><w:bottom w:val="single" w:sz="8" w:color="7F8C8D"/>'
        '<w:right w:val="single" w:sz="8" w:color="7F8C8D"/><w:insideH w:val="single" w:sz="4" w:color="AAB7B8"/>'
        '<w:insideV w:val="single" w:sz="4" w:color="AAB7B8"/></w:tblBorders></w:tblPr>'
        f'<w:tblGrid>{grid}</w:tblGrid>{"".join(xml_rows)}</w:tbl>'
        + paragraph("", size=5, after=40, line=80)
    )


def parse_markdown(text):
    lines = text.splitlines()
    out = []
    i = 0
    in_code = False
    first_h2 = True
    while i < len(lines):
        line = lines[i]
        stripped = line.strip()
        if stripped.startswith("```"):
            in_code = not in_code
            i += 1
            continue
        if in_code:
            out.append(code_paragraph(line))
            i += 1
            continue
        if stripped.startswith("|") and i + 1 < len(lines) and re.match(r"^\s*\|?\s*:?-+", lines[i + 1]):
            rows = []
            rows.append([c.strip() for c in stripped.strip("|").split("|")])
            i += 2
            while i < len(lines) and lines[i].strip().startswith("|"):
                rows.append([c.strip() for c in lines[i].strip().strip("|").split("|")])
                i += 1
            out.append(make_table(rows))
            continue
        if stripped.startswith("# "):
            out.append(paragraph(stripped[2:], size=34, color="17365D", bold=True, align="center", before=100, after=180, line=440, keep=True))
        elif stripped.startswith("## "):
            out.append(paragraph(stripped[3:], size=28, color="FFFFFF", bold=True, before=160, after=120, line=380, keep=True, fill="17365D", page_break=not first_h2))
            first_h2 = False
        elif stripped.startswith("### "):
            out.append(paragraph(stripped[4:], size=24, color="1F4E79", bold=True, before=150, after=70, line=350, keep=True))
        elif stripped == "---":
            out.append(paragraph("", size=5, after=50, line=60, border_left="17365D"))
        elif stripped.startswith(">"):
            value = stripped.lstrip(">").strip()
            if value:
                out.append(paragraph(value, size=20, color="404040", after=70, line=310, left=240, fill="FFF8E7", border_left="C65911"))
        elif re.match(r"^[-*] ", stripped):
            out.append(paragraph("• " + stripped[2:], size=20, after=45, line=300, left=260))
        elif re.match(r"^\d+\. ", stripped):
            out.append(paragraph(stripped, size=20, after=45, line=300, left=220))
        elif not stripped:
            out.append(paragraph("", size=5, after=15, line=80))
        else:
            out.append(paragraph(stripped, size=20, after=80, line=320, indent=420))
        i += 1
    return "".join(out)


def build_docx(source, output):
    source_text = source.read_text(encoding="utf-8")
    body = parse_markdown(source_text)
    document_xml = f'''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><w:body>
{body}
<w:sectPr><w:pgSz w:w="11906" w:h="16838" w:orient="portrait"/>
<w:pgMar w:top="720" w:right="720" w:bottom="720" w:left="720" w:header="360" w:footer="360" w:gutter="0"/>
<w:cols w:space="0"/><w:docGrid w:linePitch="312"/></w:sectPr></w:body></w:document>'''

    styles_xml = '''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:styles xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">
<w:docDefaults><w:rPrDefault><w:rPr><w:rFonts w:ascii="Microsoft YaHei" w:eastAsia="Microsoft YaHei" w:hAnsi="Microsoft YaHei"/><w:sz w:val="20"/><w:szCs w:val="20"/></w:rPr></w:rPrDefault>
<w:pPrDefault><w:pPr><w:spacing w:after="80" w:line="320" w:lineRule="auto"/></w:pPr></w:pPrDefault></w:docDefaults>
<w:style w:type="paragraph" w:default="1" w:styleId="Normal"><w:name w:val="Normal"/><w:qFormat/></w:style>
<w:style w:type="table" w:default="1" w:styleId="TableNormal"><w:name w:val="Normal Table"/></w:style>
</w:styles>'''

    content_types = '''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/>
<Override PartName="/word/document.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/>
<Override PartName="/word/styles.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.styles+xml"/>
<Override PartName="/word/settings.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.settings+xml"/>
<Override PartName="/docProps/core.xml" ContentType="application/vnd.openxmlformats-package.core-properties+xml"/>
<Override PartName="/docProps/app.xml" ContentType="application/vnd.openxmlformats-officedocument.extended-properties+xml"/>
</Types>'''

    root_rels = '''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
<Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="word/document.xml"/>
<Relationship Id="rId2" Type="http://schemas.openxmlformats.org/package/2006/relationships/metadata/core-properties" Target="docProps/core.xml"/>
<Relationship Id="rId3" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/extended-properties" Target="docProps/app.xml"/>
</Relationships>'''

    doc_rels = '''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
<Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles" Target="styles.xml"/>
<Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/settings" Target="settings.xml"/>
</Relationships>'''

    settings_xml = '''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:settings xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"><w:zoom w:percent="100"/><w:compat><w:compatSetting w:name="compatibilityMode" w:uri="http://schemas.microsoft.com/office/word" w:val="15"/></w:compat></w:settings>'''

    han = len(re.findall(r"[\u3400-\u4dbf\u4e00-\u9fff]", source_text))
    title = source.stem
    core_xml = f'''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<cp:coreProperties xmlns:cp="http://schemas.openxmlformats.org/package/2006/metadata/core-properties" xmlns:dc="http://purl.org/dc/elements/1.1/" xmlns:dcterms="http://purl.org/dc/terms/" xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance">
<dc:title>{escape(title)}</dc:title><dc:creator>2024302111084</dc:creator><dc:subject>xv6 Lab1-Lab5 期末复习答案库</dc:subject>
<dcterms:created xsi:type="dcterms:W3CDTF">2026-12-06T00:00:00Z</dcterms:created></cp:coreProperties>'''
    app_xml = f'''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Properties xmlns="http://schemas.openxmlformats.org/officeDocument/2006/extended-properties"><Application>Microsoft Office Word</Application><Words>{han}</Words><Characters>{han}</Characters><Company></Company><AppVersion>16.0000</AppVersion></Properties>'''

    parts = {
        "[Content_Types].xml": content_types,
        "_rels/.rels": root_rels,
        "word/document.xml": document_xml,
        "word/styles.xml": styles_xml,
        "word/settings.xml": settings_xml,
        "word/_rels/document.xml.rels": doc_rels,
        "docProps/core.xml": core_xml,
        "docProps/app.xml": app_xml,
    }
    with ZipFile(output, "w", ZIP_DEFLATED) as archive:
        for name, value in parts.items():
            archive.writestr(name, value.encode("utf-8"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", nargs="?", type=Path, default=DEFAULT_SOURCE)
    parser.add_argument("output", nargs="?", type=Path, default=DEFAULT_OUTPUT)
    args = parser.parse_args()
    build_docx(args.source.resolve(), args.output.resolve())
    print(args.output.resolve())


if __name__ == "__main__":
    main()
