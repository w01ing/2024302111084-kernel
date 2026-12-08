#!/usr/bin/env python3
"""Generate the plain black-and-white six-cell A4 reference DOCX."""

from html import escape
from pathlib import Path
import re
from zipfile import ZIP_DEFLATED, ZipFile


HERE = Path(__file__).resolve().parent
SOURCE = HERE / "期末考试单面A4手抄参考.md"
OUTPUT = HERE / "期末考试单面A4手抄参考.docx"
W_NS = "http://schemas.openxmlformats.org/wordprocessingml/2006/main"


def clean_inline(text):
    text = re.sub(r"`([^`]+)`", r"\1", text)
    text = re.sub(r"\*\*([^*]+)\*\*", r"\1", text)
    return text


def run(text, *, size=14, bold=False, mono=False):
    font = "Consolas" if mono else "Microsoft YaHei"
    props = (
        f'<w:rFonts w:ascii="{font}" w:eastAsia="Microsoft YaHei" w:hAnsi="{font}"/>'
        f'<w:sz w:val="{size}"/><w:szCs w:val="{size}"/><w:color w:val="000000"/>'
    )
    if bold:
        props += "<w:b/><w:bCs/>"
    return f'<w:r><w:rPr>{props}</w:rPr><w:t xml:space="preserve">{escape(clean_inline(text))}</w:t></w:r>'


def paragraph(text="", *, size=14, bold=False, mono=False, align="left",
              before=0, after=18, line=170, keep=False):
    keep_xml = "<w:keepNext/>" if keep else ""
    return (
        '<w:p><w:pPr>'
        f'<w:spacing w:before="{before}" w:after="{after}" w:line="{line}" w:lineRule="exact"/>'
        f'<w:jc w:val="{align}"/>{keep_xml}</w:pPr>'
        f'{run(text, size=size, bold=bold, mono=mono)}</w:p>'
    )


def parse_handcopy_area(markdown):
    start_marker = "## 二、最终手抄区"
    end_marker = "## 三、20 个自查问题"
    if start_marker not in markdown or end_marker not in markdown:
        raise ValueError("找不到 Markdown 中的最终手抄区")
    area = markdown.split(start_marker, 1)[1].split(end_marker, 1)[0]
    area = area.rsplit("---", 1)[0]

    intro = ""
    sections = {}
    current = None
    in_code = False
    for raw in area.splitlines():
        line = raw.rstrip()
        stripped = line.strip()
        heading = re.match(r"^###\s+([①②③④⑤⑥])\s+(.+)$", stripped)
        if heading:
            current = heading.group(1)
            sections[current] = {"title": heading.group(2), "items": []}
            in_code = False
            continue
        if stripped.startswith("```"):
            in_code = not in_code
            continue
        if current is None:
            if stripped and not stripped.startswith(">"):
                intro = stripped
            continue
        if in_code:
            sections[current]["items"].append(("code", line))
        elif stripped:
            sections[current]["items"].append(("text", stripped))

    if set(sections) != set("①②③④⑤⑥"):
        raise ValueError("最终手抄区必须完整包含①—⑥")
    return intro, sections


def section_xml(number, section):
    body = [paragraph(f"{number} {section['title']}", size=17, bold=True,
                      after=30, line=205, keep=True)]
    for kind, text in section["items"]:
        if kind == "code":
            body.append(paragraph(text or " ", size=12, mono=True, after=0, line=145))
        else:
            body.append(paragraph(text, size=13, after=18, line=165))
    return "".join(body)


def cell(body, width):
    return (
        '<w:tc><w:tcPr>'
        f'<w:tcW w:w="{width}" w:type="dxa"/><w:vAlign w:val="top"/>'
        '<w:tcMar><w:top w:w="65" w:type="dxa"/><w:left w:w="75" w:type="dxa"/>'
        '<w:bottom w:w="55" w:type="dxa"/><w:right w:w="75" w:type="dxa"/></w:tcMar>'
        f'</w:tcPr>{body}</w:tc>'
    )


def build_document(intro, sections):
    pairs = (("①", "④"), ("②", "⑤"), ("③", "⑥"))
    rows = []
    for left, right in pairs:
        rows.append(
            '<w:tr><w:trPr><w:cantSplit/></w:trPr>'
            + cell(section_xml(left, sections[left]), 6275)
            + cell(section_xml(right, sections[right]), 5031)
            + '</w:tr>'
        )
    board = (
        '<w:tbl><w:tblPr><w:tblW w:w="11306" w:type="dxa"/><w:tblLayout w:type="fixed"/>'
        '<w:tblBorders>'
        '<w:top w:val="single" w:sz="10" w:color="000000"/>'
        '<w:left w:val="single" w:sz="10" w:color="000000"/>'
        '<w:bottom w:val="single" w:sz="10" w:color="000000"/>'
        '<w:right w:val="single" w:sz="10" w:color="000000"/>'
        '<w:insideH w:val="single" w:sz="7" w:color="000000"/>'
        '<w:insideV w:val="single" w:sz="7" w:color="000000"/>'
        '</w:tblBorders></w:tblPr>'
        '<w:tblGrid><w:gridCol w:w="6275"/><w:gridCol w:w="5031"/></w:tblGrid>'
        + "".join(rows)
        + '</w:tbl>'
    )
    title = paragraph("操作系统架构速查卡    姓名：____________    学号：2024302111084",
                      size=19, bold=True, align="center", after=25, line=225)
    guide = paragraph(intro, size=13, bold=True, after=28, line=165)
    return f'''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:document xmlns:w="{W_NS}"><w:body>
{title}{guide}{board}
<w:sectPr><w:pgSz w:w="11906" w:h="16838" w:orient="portrait"/>
<w:pgMar w:top="300" w:right="300" w:bottom="300" w:left="300" w:header="0" w:footer="0" w:gutter="0"/>
<w:cols w:space="0"/><w:docGrid w:linePitch="145"/></w:sectPr>
</w:body></w:document>'''


def main():
    markdown = SOURCE.read_text(encoding="utf-8")
    intro, sections = parse_handcopy_area(markdown)
    document_xml = build_document(intro, sections)
    han_count = len(re.findall(r"[\u3400-\u4dbf\u4e00-\u9fff]", document_xml))

    styles_xml = f'''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:styles xmlns:w="{W_NS}"><w:docDefaults><w:rPrDefault><w:rPr>
<w:rFonts w:ascii="Microsoft YaHei" w:eastAsia="Microsoft YaHei" w:hAnsi="Microsoft YaHei"/>
<w:sz w:val="14"/><w:szCs w:val="14"/><w:color w:val="000000"/>
</w:rPr></w:rPrDefault><w:pPrDefault><w:pPr><w:spacing w:after="0" w:line="165" w:lineRule="exact"/></w:pPr></w:pPrDefault></w:docDefaults>
<w:style w:type="paragraph" w:default="1" w:styleId="Normal"><w:name w:val="Normal"/></w:style>
<w:style w:type="table" w:default="1" w:styleId="TableNormal"><w:name w:val="Normal Table"/></w:style></w:styles>'''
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
    settings_xml = f'''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:settings xmlns:w="{W_NS}"><w:zoom w:percent="100"/><w:compat><w:compatSetting w:name="compatibilityMode" w:uri="http://schemas.microsoft.com/office/word" w:val="15"/></w:compat></w:settings>'''
    core_xml = '''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<cp:coreProperties xmlns:cp="http://schemas.openxmlformats.org/package/2006/metadata/core-properties" xmlns:dc="http://purl.org/dc/elements/1.1/" xmlns:dcterms="http://purl.org/dc/terms/" xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance">
<dc:title>期末考试单面A4手抄参考（纯黑白六格版）</dc:title><dc:creator>2024302111084</dc:creator>
<dcterms:created xsi:type="dcterms:W3CDTF">2026-12-06T00:00:00Z</dcterms:created></cp:coreProperties>'''
    app_xml = f'''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Properties xmlns="http://schemas.openxmlformats.org/officeDocument/2006/extended-properties"><Application>Microsoft Office Word</Application><Pages>1</Pages><Words>{han_count}</Words><Characters>{han_count}</Characters><AppVersion>16.0000</AppVersion></Properties>'''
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
    with ZipFile(OUTPUT, "w", ZIP_DEFLATED) as archive:
        for name, value in parts.items():
            archive.writestr(name, value.encode("utf-8"))
    print(OUTPUT)


if __name__ == "__main__":
    main()
