"""Lista ou baixa CSVs de autonomia pela rede do satélite Equipe."""

import argparse
import http.client
import json
from pathlib import Path
import re
import sys
import time


class TransferenciaInterrompida(OSError):
    """Resposta transitória do painel ou download que terminou antes do esperado."""


def solicitar(conexao, alvo):
    corpo = f"4\n{alvo}".encode("utf-8")
    conexao.request("POST", "/api/arquivos-mestre", corpo,
                    {"Content-Type": "text/plain; charset=utf-8"})
    resposta = conexao.getresponse()
    if resposta.status != 200:
        try:
            erro = json.loads(resposta.read()).get("erro")
        except ValueError:
            erro = None
        tipo = TransferenciaInterrompida if resposta.status in (408, 429, 500, 502, 503, 504) else OSError
        raise tipo(erro or f"A Equipe respondeu HTTP {resposta.status}.")
    return resposta


def listar(conexao, busca):
    posicao = 0
    while True:
        alvo = f"{posicao}:{busca}" if busca else str(posicao)
        with solicitar(conexao, alvo) as resposta:
            pagina = json.loads(resposta.read())
        arquivos = pagina["arquivos"]
        for item in arquivos:
            print(f'{item["nome"]}\t{item["bytes"]} bytes')
        if not pagina["mais"] or not arquivos:
            return
        posicao += len(arquivos)


def baixar_uma_vez(conexao, nome, arquivo):
    if arquivo.exists():
        raise FileExistsError(f"O arquivo {arquivo} já existe.")
    with solicitar(conexao, nome) as resposta:
        tamanho = resposta.getheader("X-File-Bytes", "")
        if not tamanho.isascii() or not tamanho.isdecimal():
            raise OSError("O Mestre não informou o tamanho do CSV.")
        esperado = int(tamanho)
        gravado = 0
        saida = arquivo.open("xb")
        try:
            with saida:
                while bloco := resposta.read(32768):
                    gravado += len(bloco)
                    if gravado > esperado:
                        raise OSError("O tamanho recebido excedeu o informado pelo Mestre.")
                    saida.write(bloco)
                if gravado != esperado:
                    raise TransferenciaInterrompida(f"Download incompleto ({gravado} de {esperado} bytes).")
        except (Exception, KeyboardInterrupt):
            arquivo.unlink(missing_ok=True)
            raise
    print(arquivo.resolve())


def baixar(conexao, nome, destino):
    for tentativa in range(5):
        try:
            baixar_uma_vez(conexao, nome, destino / nome)
            return
        except (TransferenciaInterrompida, ConnectionError, http.client.RemoteDisconnected,
                http.client.IncompleteRead):
            conexao.close()
            if tentativa == 4:
                raise
            print(f"Conexão instável. Tentando novamente ({tentativa + 2}/5)…", file=sys.stderr)
            time.sleep(0.3 * (tentativa + 1))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("arquivo", nargs="?", help="Nome do CSV. Omita para listar os arquivos.")
    parser.add_argument("--buscar", default="", help="Texto para filtrar nomes na listagem.")
    parser.add_argument("--equipe", default="192.168.4.1", help="Endereço do satélite Equipe.")
    parser.add_argument("--destino", type=Path, default=Path.cwd(), help="Diretório de download.")
    args = parser.parse_args()
    if args.arquivo and not re.fullmatch(r"[A-Za-z0-9_-]{1,31}\.[cC][sS][vV]", args.arquivo):
        parser.error("Informe um nome de arquivo de autonomia com extensão .csv.")
    if not re.fullmatch(r"[A-Za-z0-9_.-]{0,35}", args.buscar):
        parser.error("Use letras, números, ponto, hífen ou sublinhado na busca.")
    conexao = http.client.HTTPConnection(args.equipe, timeout=30)
    try:
        if args.arquivo:
            baixar(conexao, args.arquivo, args.destino)
        else:
            listar(conexao, args.buscar)
        return 0
    except (OSError, http.client.HTTPException, ValueError, KeyError) as erro:
        print(erro, file=sys.stderr)
        return 1
    finally:
        conexao.close()


if __name__ == "__main__":
    sys.exit(main())
