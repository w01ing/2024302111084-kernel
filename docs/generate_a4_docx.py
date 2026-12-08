#!/usr/bin/env python3
"""Generate the one-page handwritten A4 reference as a diagram-heavy DOCX."""

from html import escape
from pathlib import Path
import re
from zipfile import ZIP_DEFLATED, ZipFile


HERE = Path(__file__).resolve().parent
OUTPUT = HERE / "期末考试单面A4手抄参考.docx"

NS = (
    'xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main" '
    'xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships" '
    'xmlns:mc="http://schemas.openxmlformats.org/markup-compatibility/2006" '
    'mc:Ignorable="w14"'
)


def run(text, *, bold=False, size=130, color="1F1F1F", font="Microsoft YaHei"):
    # Call sites use tenths of a half-point for convenient fine tuning:
    # 100 -> w:sz=10 -> 5 pt, 130 -> 6.5 pt, 210 -> 10.5 pt.
    half_points = max(10, round(size / 10))
    props = [
        f'<w:rFonts w:ascii="{font}" w:eastAsia="{font}" w:hAnsi="{font}"/>',
        f'<w:sz w:val="{half_points}"/><w:szCs w:val="{half_points}"/>',
        f'<w:color w:val="{color}"/>',
    ]
    if bold:
        props.append("<w:b/><w:bCs/>")
    segments = text.split("\n")
    text_xml = "<w:br/>".join(f'<w:t>{escape(segment)}</w:t>' for segment in segments)
    return f'<w:r><w:rPr>{"".join(props)}</w:rPr>{text_xml}</w:r>'


def para(text="", *, bold=False, size=130, color="1F1F1F", align="left",
         before=0, after=0, line=155, keep=False, fill=None, font="Microsoft YaHei"):
    ppr = [
        f'<w:spacing w:before="{before}" w:after="{after}" w:line="{line}" w:lineRule="exact"/>',
        f'<w:jc w:val="{align}"/>',
    ]
    if keep:
        ppr.append("<w:keepNext/>")
    if fill:
        ppr.append(f'<w:shd w:val="clear" w:color="auto" w:fill="{fill}"/>')
    return f'<w:p><w:pPr>{"".join(ppr)}</w:pPr>{run(text, bold=bold, size=size, color=color, font=font)}</w:p>'


def rich_para(parts, *, align="left", before=0, after=0, line=155):
    rs = []
    for text, opts in parts:
        rs.append(run(text, **opts))
    return (
        '<w:p><w:pPr>'
        f'<w:spacing w:before="{before}" w:after="{after}" w:line="{line}" w:lineRule="exact"/>'
        f'<w:jc w:val="{align}"/></w:pPr>{"".join(rs)}</w:p>'
    )


def cell(content, width, *, fill="FFFFFF", valign="top", margin=45, border=None):
    if isinstance(content, str):
        body = content
    else:
        body = "".join(content)
    if not body.endswith("</w:p>"):
        body += para("", size=20, line=20)
    tc_borders = ""
    if border:
        tc_borders = (
            '<w:tcBorders>'
            f'<w:top w:val="single" w:sz="{border}" w:color="526777"/>'
            f'<w:left w:val="single" w:sz="{border}" w:color="526777"/>'
            f'<w:bottom w:val="single" w:sz="{border}" w:color="526777"/>'
            f'<w:right w:val="single" w:sz="{border}" w:color="526777"/>'
            '</w:tcBorders>'
        )
    return (
        '<w:tc><w:tcPr>'
        f'<w:tcW w:w="{width}" w:type="dxa"/><w:shd w:val="clear" w:color="auto" w:fill="{fill}"/>'
        f'<w:vAlign w:val="{valign}"/>{tc_borders}'
        '<w:tcMar>'
        f'<w:top w:w="{margin}" w:type="dxa"/><w:left w:w="{margin}" w:type="dxa"/>'
        f'<w:bottom w:w="{margin}" w:type="dxa"/><w:right w:w="{margin}" w:type="dxa"/>'
        '</w:tcMar></w:tcPr>'
        f'{body}</w:tc>'
    )


def row(cells, *, height=None, exact=False):
    pr = '<w:cantSplit/>'
    if height is not None:
        rule = "exact" if exact else "atLeast"
        pr += f'<w:trHeight w:val="{height}" w:hRule="{rule}"/>'
    return f'<w:tr><w:trPr>{pr}</w:trPr>{"".join(cells)}</w:tr>'


def table(rows, widths, *, width=None, border=8, inside=5, margin=25, layout="fixed"):
    width = width or sum(widths)
    borders = ""
    if border:
        borders = (
            '<w:tblBorders>'
            f'<w:top w:val="single" w:sz="{border}" w:color="526777"/>'
            f'<w:left w:val="single" w:sz="{border}" w:color="526777"/>'
            f'<w:bottom w:val="single" w:sz="{border}" w:color="526777"/>'
            f'<w:right w:val="single" w:sz="{border}" w:color="526777"/>'
            f'<w:insideH w:val="single" w:sz="{inside}" w:color="9EACB5"/>'
            f'<w:insideV w:val="single" w:sz="{inside}" w:color="9EACB5"/>'
            '</w:tblBorders>'
        )
    return (
        '<w:tbl><w:tblPr>'
        f'<w:tblW w:w="{width}" w:type="dxa"/><w:tblLayout w:type="{layout}"/>{borders}'
        '<w:tblCellMar>'
        f'<w:top w:w="{margin}" w:type="dxa"/><w:left w:w="{margin}" w:type="dxa"/>'
        f'<w:bottom w:w="{margin}" w:type="dxa"/><w:right w:w="{margin}" w:type="dxa"/>'
        '</w:tblCellMar></w:tblPr>'
        f'<w:tblGrid>{"".join(f"<w:gridCol w:w=\"{w}\"/>" for w in widths)}</w:tblGrid>'
        f'{"".join(rows)}</w:tbl>'
    )


def title(text, number):
    return para(f"{number}  {text}", bold=True, size=154, color="FFFFFF", fill="17365D", line=190, after=35)


def arrow_cell(symbol, width=180):
    return cell(para(symbol, bold=True, size=120, color="C00000", align="center", line=150), width, fill="FFFFFF", valign="center", margin=5, border=0)


def box(text, width, fill, *, size=116, color="17365D"):
    return cell(para(text, bold=True, size=size, color=color, align="center", line=145), width,
                fill=fill, valign="center", margin=20, border=8)


# ① Trap/return: actual framed states, with a right-side snapshot column.
trap_rows = [
    row([
        box("用户程序 / 用户栈", 3900, "E2F0D9", size=120),
        box("用户态", 1450, "E2F0D9", size=104),
    ], height=390, exact=True),
    row([
        cell(para("↓  系统调用 / 中断 / 异常", bold=True, size=112, color="C00000", align="center", line=135), 3900, fill="FFFFFF", valign="center", margin=5, border=0),
        cell(para("页表/栈不变", size=96, align="center", line=115), 1450, fill="FFF2CC", valign="center", margin=5, border=0),
    ], height=300, exact=True),
    row([
        box("跳板入口(uservec)\n存陷阱帧 → 内核栈 → 内核页表", 3900, "FCE4D6", size=106),
        box("内核态", 1450, "FCE4D6", size=102),
    ], height=580, exact=True),
    row([
        box("用户陷阱处理(usertrap)\n系统调用 / 时钟 / 写时复制", 3900, "DDEBF7", size=106),
        box("内核页表/栈", 1450, "DDEBF7", size=98),
    ], height=510, exact=True),
    row([
        box("返回准备(usertrapret) → 跳板返回(userret) → sret\n内核页表→用户页表；恢复陷阱帧", 3900, "E4DFEC", size=96),
        box("回用户态", 1450, "E4DFEC", size=102),
    ], height=560, exact=True),
]
trap_diagram = table(trap_rows, [3900, 1450], border=0, inside=0, margin=8)
trap_text = rich_para([
    ("硬件不换栈/页表；", {"bold": True, "size": 116, "color": "C00000"}),
    ("系统调用返回地址+4，缺页原指令重试。跳板双页表同址同物理页；陷阱帧每进程、用户禁访。_entry设8KiB栈；mret完成机器态→内核态。", {"size": 108}),
], line=142, before=35)
trap_content = [title("陷入返回", "①"), trap_diagram]


# ② Three stacks and two kinds of saved state.
stack_widths = [850, 170, 1050, 170, 1170, 170, 1050, 170, 850]
stack_flow = table([
    row([
        box("A 用户栈", 850, "E2F0D9", size=98), arrow_cell("→", 170),
        box("A 内核栈", 1050, "FCE4D6", size=98), arrow_cell("→", 170),
        box("每核\n独立调度器栈", 1170, "DDEBF7", size=90), arrow_cell("→", 170),
        box("B 内核栈", 1050, "FCE4D6", size=98), arrow_cell("→", 170),
        box("B 用户栈", 850, "E2F0D9", size=98),
    ], height=720, exact=True),
], stack_widths, border=0, inside=0, margin=4)
stack_boundary = table([
    row([
        box("陷入 / 特权返回\n陷阱帧：完整用户现场", 1680, "E2F0D9", size=96),
        box("进程调度(sched) ↔ 调度器\n内核切换(swtch)：上下文", 1980, "DDEBF7", size=92),
        box("上下文：返回地址/栈指针等\n仅内核执行流", 1690, "E4DFEC", size=92),
    ], height=620, exact=True)
], [1680, 1980, 1690], border=0, inside=0, margin=5)
stack_text = rich_para([
    ("进程调度前：", {"bold": True, "size": 112, "color": "C00000"}),
    ("只持进程锁、关中断、状态非运行；锁跨内核切换交接。调度器必须用独立栈，防退出进程栈仍被占用或并发覆盖。", {"size": 106}),
], line=142, before=35)
stack_content = [title("三栈与内核上下文", "②"), stack_flow, stack_boundary]


# ③ User virtual address layout.
va_rows = [
    row([cell(para("高\nMAXVA", bold=True, size=102, color="C00000", align="center", line=125), 570, fill="FFFFFF", valign="center", margin=5, border=0),
         box("跳板页：可读执行，用户禁访", 3000, "FCE4D6", size=104),
         box("", 1780, "FFF2CC", size=94)], height=400, exact=True),
    row([cell(para("↓", bold=True, size=116, color="C00000", align="center"), 570, fill="FFFFFF", valign="center", margin=5, border=0),
         box("陷阱帧页：可读写，用户禁访", 3000, "E4DFEC", size=104),
         box("", 1780, "E4DFEC", size=102)], height=400, exact=True),
    row([cell(para("", size=80), 570, fill="FFFFFF", border=0), box("空  洞", 3000, "F2F2F2", size=104), box("", 1780, "F2F2F2", size=100)], height=270, exact=True),
    row([cell(para("0x41000\n↓", bold=True, size=94, align="center", line=115), 570, fill="FFFFFF", valign="center", margin=5, border=0),
         box("用户栈：用户可读写  ↓", 3000, "E2F0D9", size=108),
         box("0x40000..41000", 1780, "E2F0D9", size=96)], height=390, exact=True),
    row([cell(para("0x3f000", bold=True, size=92, align="center"), 570, fill="FFFFFF", valign="center", margin=5, border=0),
         box("保护页：未映射 / 无物理页", 3000, "F8CBAD", size=104, color="9C0006"),
         box("1 page", 1780, "F8CBAD", size=96, color="9C0006")], height=390, exact=True),
    row([cell(para("", size=80), 570, fill="FFFFFF", border=0), box("空洞｜堆：用户可读写 ↑", 3000, "FFF2CC", size=102), box("", 1780, "FFF2CC", size=98)], height=330, exact=True),
    row([cell(para("低\n0", bold=True, size=102, color="C00000", align="center", line=120), 570, fill="FFFFFF", valign="center", margin=5, border=0),
         box("数据：读写｜只读数据：只读｜代码：读执行", 3000, "DDEBF7", size=92),
         box("", 1780, "DDEBF7", size=100)], height=430, exact=True),
]
va_diagram = table(va_rows, [570, 3000, 1780], border=0, inside=0, margin=5)
va_text = rich_para([
    ("低→高：代码/数据→堆→空洞→保护页→用户栈→高址保留页。", {"bold": True, "size": 104, "color": "17365D"}),
    ("中间页表项只指下级，叶子才有权限。用户拷贝验溢出并逐页重查；扩堆全成功才改大小，内存不足逆序撤销。", {"size": 104}),
], line=136, before=30)
va_content = [title("用户地址布局", "③"), va_diagram]


# ④ COW before/after relationship.
cow_shared = table([
    row([
        box("父页表项\n只读+写时复制", 1250, "DDEBF7", size=94), arrow_cell("→", 260),
        box("共享物理页\n引用数=2", 1550, "FFF2CC", size=104, color="9C6500"), arrow_cell("←", 260),
        box("子页表项\n只读+写时复制", 1250, "DDEBF7", size=94),
    ], height=650, exact=True),
], [1250, 260, 1550, 260, 1250], border=0, inside=0, margin=5)
cow_fault = table([
    row([box("写缺页 → usertrap → 写时复制处理(cow_alloc，锁内复查引用)", 4570, "FCE4D6", size=98, color="9C0006")], height=380, exact=True),
    row([
        box("引用数=1\n原物理页恢复可写", 2250, "E2F0D9", size=98),
        box("引用数>1\n分配→复制→换页表项→旧引用减一", 2320, "E4DFEC", size=90),
    ], height=650, exact=True),
    row([box("清地址转换缓存(sfence.vma) → 原指令重试", 4570, "DDEBF7", size=98)], height=330, exact=True),
], [2250, 2320], border=0, inside=0, margin=5)
cow_text = rich_para([
    ("只将原可写页标写时复制；", {"bold": True, "size": 106, "color": "C00000"}),
    ("代码页保持只读。分配使引用0→1，共享加一，解映射减一，1→0才回收；漏增会提前释放，漏减会泄漏。多核把查引用、换映射和减引用放在同一锁内。", {"size": 102}),
], line=136, before=30)
cow_content = [title("写时复制", "④"), cow_shared, cow_fault]


# ⑤ Process state and lock handoff.
state_flow = table([
    row([
        box("空闲", 590, "F2F2F2", size=92), arrow_cell("→", 120),
        box("已占", 530, "FFF2CC", size=92), arrow_cell("→", 120),
        box("可运行", 750, "E2F0D9", size=92), arrow_cell("⇄", 140),
        box("运行", 700, "DDEBF7", size=92), arrow_cell("→", 120),
        box("僵尸", 680, "FCE4D6", size=92), arrow_cell("→", 120),
        box("空闲", 590, "F2F2F2", size=92),
    ], height=430, exact=True),
], [590,120,530,120,750,140,700,120,680,120,590], border=0, inside=0, margin=2)
sleep_flow = table([
    row([box("消费者", 880, "DDEBF7", size=98), box("条件锁检查 → 取进程锁 → 放条件锁 → 睡眠", 3690, "FFFFFF", size=94)], height=500, exact=True),
    row([box("生产者", 880, "FCE4D6", size=98), box("改变条件 → 唤醒(wakeup)", 3690, "FFFFFF", size=96)], height=430, exact=True),
    row([box("消费者", 880, "E2F0D9", size=98), box("重拿条件锁 → 循环复查", 3690, "FFFFFF", size=96)], height=400, exact=True),
], [880, 3690], border=8, inside=5, margin=10)
state_text = rich_para([
    ("持自旋锁或处理中断时不可睡眠。", {"bold": True, "size": 104, "color": "C00000"}),
    ("串口：领取中断→字符→32B行缓冲→换行提交/唤醒→完成中断；时钟先重设再统计/让出。exec先取旧参数，旁路构造新页表和对齐栈；完整后提交，失败保留旧程序。", {"size": 98}),
], line=130, before=25)
state_content = [title("状态睡眠", "⑤"), state_flow, sleep_flow]


# ⑥ Design-question pipeline and personalized values.
design_widths = [680, 90, 800, 90, 980, 90, 720, 90, 910, 90]
design_flow = table([
    row([
        box("用户接口", 680, "E2F0D9", size=94), arrow_cell("→", 90),
        box("系统调用\n取参数", 800, "DDEBF7", size=92), arrow_cell("→", 90),
        box("所属模块\n锁内快照", 980, "FFF2CC", size=92), arrow_cell("→", 90),
        box("解业务锁", 720, "FCE4D6", size=90), arrow_cell("→", 90),
        box("全区验址\n复制到用户", 910, "E4DFEC", size=90), arrow_cell("→", 90),
    ], height=720, exact=True),
], design_widths, border=0, inside=0, margin=3)
failure_box = table([
    row([box("约束答法：写出两个边界；若违反，下一步具体怎样坏", 4570, "F8CBAD", size=100, color="9C0006")], height=390, exact=True),
    row([box("失败：未提交不可见；按所有权逆序回滚", 4570, "FFF2CC", size=104)], height=340, exact=True),
], [4570], border=0, inside=0, margin=5)
design_text = rich_para([
    ("陷阱帧≠上下文；改表清缓存；持锁不睡眠/拷贝；完整才提交。末7分查四列、快照、失效、异常并发。", {"size": 96}),
], line=126, before=25)
params = rich_para([
    ("行缓冲32B；时钟2；高址优先；保护页1；彩票13→32；全局引用数组；预算236；被杀先退出。", {"size": 96}),
], line=126, before=20)
design_content = [title("易错末检", "⑥"), design_flow, failure_box, design_text, params]


# Header and main two-column board.
header = para("【OS 架构速查卡】 姓名：____________   学号：2024302111084", bold=True,
              size=210, color="17365D", align="center", line=245, after=25)
formula = table([
    row([cell(para("题1 四阶段×四列：阶段｜特权级+页表/栈｜触发+动作｜模块/结构", bold=True, size=104, color="17365D", line=130), 11306, fill="EAF2F8", margin=25)], height=230, exact=True),
    row([cell(para("题2 快照：归属｜用户/内核权限｜页表/栈+现场｜状态/锁；机制=目的→做法→下一步失效", bold=True, size=98, color="7F6000", line=130), 11306, fill="FFF2CC", margin=25)], height=230, exact=True),
    row([cell(para("题3 3.1分层流程；3.2两个“边界+约束+后果”；3.3异常/并发/权衡/回滚", bold=True, size=100, color="9C0006", line=130), 11306, fill="FCE4D6", margin=25)], height=230, exact=True),
], [11306], border=8, inside=4, margin=0)

main_rows = [
    row([
        cell(trap_content, 6300, fill="F8FBFD", margin=55),
        cell(cow_content, 5006, fill="FFFCF7", margin=55),
    ], height=4550, exact=True),
    row([
        cell(stack_content, 6300, fill="F8FBFD", margin=55),
        cell(state_content, 5006, fill="FFFCF7", margin=55),
    ], height=4000, exact=True),
    row([
        cell(va_content, 6300, fill="F8FBFD", margin=55),
        cell(design_content, 5006, fill="FFFCF7", margin=55),
    ], height=5000, exact=True),
]
main_table = table(main_rows, [6300, 5006], width=11306, border=14, inside=10, margin=0)

document_xml = f'''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:document {NS}><w:body>
{header}{formula}{para('', size=20, line=30)}{main_table}
<w:sectPr>
  <w:pgSz w:w="11906" w:h="16838" w:orient="portrait"/>
  <w:pgMar w:top="300" w:right="300" w:bottom="300" w:left="300" w:header="0" w:footer="0" w:gutter="0"/>
  <w:cols w:space="0"/><w:docGrid w:linePitch="130"/>
</w:sectPr></w:body></w:document>'''

han_count = len(re.findall(r"[\u3400-\u4dbf\u4e00-\u9fff]", document_xml))

styles_xml = '''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:styles xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">
  <w:docDefaults>
    <w:rPrDefault><w:rPr><w:rFonts w:ascii="Microsoft YaHei" w:eastAsia="Microsoft YaHei" w:hAnsi="Microsoft YaHei"/><w:sz w:val="13"/><w:szCs w:val="13"/></w:rPr></w:rPrDefault>
    <w:pPrDefault><w:pPr><w:spacing w:before="0" w:after="0" w:line="150" w:lineRule="exact"/></w:pPr></w:pPrDefault>
  </w:docDefaults>
  <w:style w:type="paragraph" w:default="1" w:styleId="Normal"><w:name w:val="Normal"/><w:qFormat/></w:style>
  <w:style w:type="table" w:default="1" w:styleId="TableNormal"><w:name w:val="Normal Table"/><w:uiPriority w:val="99"/></w:style>
</w:styles>'''

content_types = '''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
  <Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>
  <Default Extension="xml" ContentType="application/xml"/>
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
<w:settings xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">
  <w:zoom w:percent="90"/><w:doNotAutoCompressPictures/><w:compat><w:compatSetting w:name="compatibilityMode" w:uri="http://schemas.microsoft.com/office/word" w:val="15"/></w:compat>
</w:settings>'''

core_xml = '''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<cp:coreProperties xmlns:cp="http://schemas.openxmlformats.org/package/2006/metadata/core-properties" xmlns:dc="http://purl.org/dc/elements/1.1/" xmlns:dcterms="http://purl.org/dc/terms/" xmlns:dcmitype="http://purl.org/dc/dcmitype/" xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance">
  <dc:title>期末考试单面A4手抄架构卡</dc:title><dc:creator>2024302111084</dc:creator><dc:subject>xv6 Lab1-Lab5 exam reference</dc:subject>
  <dcterms:created xsi:type="dcterms:W3CDTF">2026-12-06T00:00:00Z</dcterms:created><dcterms:modified xsi:type="dcterms:W3CDTF">2026-12-06T00:00:00Z</dcterms:modified>
</cp:coreProperties>'''

app_xml = f'''<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Properties xmlns="http://schemas.openxmlformats.org/officeDocument/2006/extended-properties" xmlns:vt="http://schemas.openxmlformats.org/officeDocument/2006/docPropsVTypes">
  <Application>Microsoft Office Word</Application><Pages>1</Pages><Words>{han_count}</Words><Characters>{han_count}</Characters><Company></Company><AppVersion>16.0000</AppVersion>
</Properties>'''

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

with ZipFile(OUTPUT, "w", compression=ZIP_DEFLATED) as archive:
    for name, data in parts.items():
        archive.writestr(name, data.encode("utf-8"))

print(OUTPUT)
