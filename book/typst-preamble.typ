// Inserted by build-pdf.sh into the generated .typ, after pandoc's
// own preamble and before the outline. Quiet print styling:
// serif body, slate-blue headings, light code blocks.
#set text(font: ("Libertinus Serif", "Georgia"), size: 11pt, lang: "en", hyphenate: true)
#set par(justify: true, leading: 0.75em, spacing: 0.65em)
#show heading.where(level: 1): it => block(above: 1.4em, below: 0.8em)[
  #text(size: 17pt, fill: rgb(38, 38, 38), weight: "bold")[#it.body]
]
#show heading.where(level: 2): it => block(above: 1.1em, below: 0.55em)[
  #text(size: 13pt, fill: rgb(38, 38, 38), weight: "bold")[#it.body]
]
#show heading.where(level: 3): it => block(above: 0.9em, below: 0.4em)[
  #text(size: 11.5pt, weight: "bold")[#it.body]
]
#show raw.where(block: true): it => block(fill: rgb(247, 247, 244), stroke: rgb(214, 214, 205) + 0.5pt, inset: 10pt, radius: 3pt, above: 0.7em, below: 0.7em)[
  #text(size: 8.8pt, font: ("DejaVu Sans Mono", "Courier New"))[#it]
]
#show link: it => text(fill: rgb(38, 38, 38))[#it]
