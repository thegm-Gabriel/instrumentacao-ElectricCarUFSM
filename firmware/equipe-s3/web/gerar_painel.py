"""Gera o recurso HTML embutido no firmware, sem dependências externas."""

import base64
import gzip
import re
from io import BytesIO
from pathlib import Path


ROOT = Path(__file__).resolve().parent
TARGET = ROOT.parent / "src" / "servicos" / "painel_web.c"
LOGO = ROOT.parent.parent / "compartilhado" / "web" / "logo_carro_eletrico.png"
FONT_SIZE = re.compile(r"(\bfont-size\s*:\s*)([^;{}!]+)")


def aplicar_escala_tipografica(css: str) -> str:
    """Preserva a escala responsiva e mantém a preferência independente do zoom."""
    def ajustar(match: re.Match[str]) -> str:
        property_name, expression = match.groups()
        if not re.search(r"\dpx\b", expression):
            return match[0]
        return f"{property_name}calc(({expression.strip()}) * var(--panel-font-scale, 1))"

    return FONT_SIZE.sub(ajustar, css)


def montar_html(url_logo: str | None = None) -> str:
    html = (ROOT / "index.html").read_text(encoding="utf-8")
    css = (ROOT / "style.css").read_text(encoding="utf-8")
    css += "\n" + (ROOT / "layout.css").read_text(encoding="utf-8")
    js = (ROOT / "app.js").read_text(encoding="utf-8")
    html = html.replace("/* NEXUS_CSS */", aplicar_escala_tipografica(css)).replace("/* NEXUS_JS */", js)
    if url_logo is None:
        url_logo = "data:image/png;base64," + base64.b64encode(LOGO.read_bytes()).decode("ascii")
    html = html.replace("/* PROJECT_LOGO */", url_logo)
    return html


def adicionar_recurso_binario(lines: list[str], nome: str, dados: bytes) -> None:
    lines.extend(["", f"const char {nome}[] ="])
    for offset in range(0, len(dados), 192):
        chunk = dados[offset : offset + 192]
        lines.append('    "' + "".join(f"\\x{byte:02x}" for byte in chunk) + '"')
    lines[-1] += ";"
    lines.extend(["", f"const size_t {nome}_TAMANHO = sizeof({nome}) - 1;"])


def main() -> None:
    html = montar_html("/assets/logo.png")
    lines = ["// Gerado por web/gerar_painel.py. Edite os arquivos em web/.",
             '#include "servicos/painel_web.h"', "", "const char PAGINA_WEB[] ="]
    for offset in range(0, len(html), 900):
        chunk = html[offset:offset + 900]
        escaped = chunk.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
        escaped = escaped.replace("??", "?\\?")
        lines.append(f'    "{escaped}"')
    lines[-1] += ";"
    compactado = BytesIO()
    with gzip.GzipFile(fileobj=compactado, mode="wb", mtime=0) as arquivo:
        arquivo.write(html.encode("utf-8"))
    gzip_html = compactado.getvalue()
    adicionar_recurso_binario(lines, "PAGINA_WEB_GZIP", gzip_html)
    adicionar_recurso_binario(lines, "LOGO_WEB_PNG", LOGO.read_bytes())
    TARGET.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"Gerado {TARGET} ({len(html.encode('utf-8'))} bytes de HTML, {len(gzip_html)} com gzip)")


if __name__ == "__main__":
    main()
