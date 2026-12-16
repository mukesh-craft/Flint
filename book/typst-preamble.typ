// Inserted by build-pdf.sh into the generated .typ, after pandoc's
// own preamble and before the outline. Quiet print styling:
// serif body, slate-blue headings, light code blocks.
#set text(font: ("Libertinus Serif", "Georgia"), size: 11pt, lang: "en")
#set par(justify: true, leading: 0.72em)
#show heading.where(level: 1): it => block(above: 1.4em, below: 0.8em)[
  #text(size: 17pt, fill: rgb(27, 58, 92), weight: "bold")[#it.body]
]
#show heading.where(level: 2): it => block(above: 1.1em, below: 0.55em)[
  #text(size: 13pt, fill: rgb(27, 58, 92), weight: "bold")[#it.body]
]
#show heading.where(level: 3): it => block(above: 0.9em, below: 0.4em)[
  #text(size: 11.5pt, weight: "bold")[#it.body]
]
#show raw.where(block: true): it => block(fill: rgb(244, 244, 241), inset: 8pt, radius: 2pt, above: 0.7em, below: 0.7em)[
  #text(size: 8.8pt, font: ("DejaVu Sans Mono", "Courier New"))[#it]
]
#show link: it => text(fill: rgb(27, 58, 92))[#it]
