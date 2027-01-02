#!/usr/bin/env python3
"""Build the embedded pt-BR globaltext table (5050 NUL-terminated Latin-1 strings).

The game ships English/French/German/Spanish/Italian GLOBALTEXT packs, but no
Portuguese (Brazil) pack. This tool translates the 5050 English strings with
the public Chrome-extension Google Translate endpoint and writes the compact
binary blob embedded in the APK (src/wos/lang_ptbr.bin). The original game
files are never modified; the port only overrides the text pointers at runtime.

Usage:
  python3 tools/build_ptbr_lang.py --english-bin /tmp/lang_ENGLISH.bin \
      --output src/wos/lang_ptbr.bin --cache /tmp/ptbr_cache.json

The .LANG input blob can be carved from game/packs/GLOBALTEXT_ENGLISH.XEPACK
with scripts/pack/xepack.py and parsed with scripts/pack/lang.py.
"""
import argparse
import json
import os
import re
import sys
import time
import unicodedata
import urllib.error
import urllib.parse
import urllib.request

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "scripts", "pack"))
import lang as wos_lang  # noqa: E402

EXPECTED_STRINGS = 5050
ENDPOINT = "https://clients5.google.com/translate_a/t?client=dict-chrome-ex&sl=en&tl=pt-BR"

# Small post-edit table for short UI labels the machine endpoint reads out of context
# (e.g. "ROUND" as a shape, "QUIT" as giving up, "BEST TIME" as an hour).
MANUAL_OVERRIDES = {
    "ACHIEVEMENTS": "CONQUISTAS",
    "BEST TIME": "MELHOR TEMPO",
    "HIGH SCORE": "RECORDE",
    "ROUND": "RODADA",
    "QUIT": "SAIR",
    # Save / load / storage prompts and core menu labels that the endpoint left in English.
    "NEW GAME": "NOVO JOGO",
    "LOAD": "CARREGAR",
    "SAVE": "SALVAR",
    "LOAD SUCCESSFUL": "CARREGADO COM SUCESSO",
    "SAVE SUCCESSFUL": "SALVO COM SUCESSO",
    "SAVE UNSUCCESSFUL": "FALHA AO SALVAR",
    "OVERWRITE SUCCESSFUL": "SOBRESCRIÇÃO CONCLUÍDA",
    "FORMAT SUCCESSFUL": "FORMATAÇÃO CONCLUÍDA",
    "FREE MORE BLOCKS": "LIBERAR MAIS BLOCOS",
    "RETRY CHECK": "VERIFICAR NOVAMENTE",
    "FORMATTING HARD DRIVE.  PLEASE DON'T TURN OFF YOUR CONSOLE.":
        "FORMATANDO O DISCO RÍGIDO.  NÃO DESLIGUE O CONSOLE.",
    "LOADING GAME.  PLEASE DON'T TURN OFF YOUR XBOX 360 CONSOLE.":
        "CARREGANDO JOGO.  NÃO DESLIGUE O CONSOLE XBOX 360.",
    "SAVING CONTENT.  PLEASE DON'T TURN OFF YOUR CONSOLE.":
        "SALVANDO CONTEÚDO.  NÃO DESLIGUE O CONSOLE.",
    "ARE YOU SURE YOU WANT TO SAVE? YOUR CURRENT SAVE WILL BE OVERWRITTEN.":
        "TEM CERTEZA DE QUE DESEJA SALVAR? SEU SAVE ATUAL SERÁ SOBRESCRITO.",
    "ANY UNSAVED PROGRESS WILL BE LOST IF YOU LOAD A GAME.  PROCEED WITH LOAD?":
        "QUALQUER PROGRESSO NÃO SALVO SERÁ PERDIDO SE VOCÊ CARREGAR UM JOGO.  CONTINUAR A CARREGAR?",
    "ANY UNSAVED PROGRESS WILL BE LOST IF YOU START A NEW GAME.  PROCEED WITH NEW GAME?":
        "QUALQUER PROGRESSO NÃO SALVO SERÁ PERDIDO SE VOCÊ INICIAR UM NOVO JOGO.  INICIAR NOVO JOGO?",
    "Sign-In Warning": "Aviso de entrada",
    "You haven't signed in!  Unless you sign in with a valid gamer profile, your progress will not be saved.":
        "Você não está conectado!  A menos que entre com um perfil de jogador válido, seu progresso não será salvo.",
    "Continue": "Continuar",
    "Sign In": "Entrar",
    "No Storage Device Selected": "Nenhum dispositivo de armazenamento selecionado",
    "No storage device was selected.  Your progress will not be saved without a valid storage device.":
        "Nenhum dispositivo de armazenamento foi selecionado.  Seu progresso não será salvo sem um dispositivo válido.",
    "Select Storage": "Selecionar armazenamento",
    "Use Flashbangs": "Usar granadas de luz",
    "Use Flashbangs 1": "Usar granadas de luz 1",
    "Use Flashbangs 4": "Usar granadas de luz 4",
    "Use Flashbangs 5": "Usar granadas de luz 5",
    "Increases the total number of aerial hits in Combo":
        "Aumenta o número total de acertos aéreos no Combo",
    "Adds web damage to the final hit of the combo":
        "Adiciona dano de teia ao golpe final do combo",
    "An area web attack that subdues all nearby enemies":
        "Um ataque de teia em área que subjuga todos os inimigos próximos",
    "Increases the effective radius of the Web-Blizzard":
        "Aumenta o raio efetivo do Web-Blizzard",
    "Maximum increase in effective radius for the Web-Blizzard":
        "Aumento máximo do raio efetivo do Web-Blizzard",
    "A downward angled kick effective for connecting air or ground combos":
        "Um chute descendente eficaz para conectar combos aéreos ou terrestres",
    "Shared between Suit colors": "Compartilhado entre as cores do traje",
    "Experience Points are gained through ground, wall, and air attacks.":
        "Os Pontos de Experiência são obtidos por ataques terrestres, em paredes e aéreos.",
    "Defeat Prisoners": "Derrote os prisioneiros",
    "Protect the A.P.C.": "Proteja o A.P.C.",
    "Defend civilians running to A.P.C.": "Defenda os civis que correm para o A.P.C.",
    "A.P.C. Destroyed": "A.P.C. destruído",
    "Too far from A.P.C.": "Muito longe do A.P.C.",
    "Carry civilians trapped on ledge to A.P.C.": "Leve os civis presos na borda até o A.P.C.",
    "Need a Lift": "Precisa de carona",
    "Escort the A.P.C.": "Escorte o A.P.C.",
    "Protect the A.P.C. and save as many civilians as possible":
        "Proteja o A.P.C. e salve o máximo de civis possível",
    "More Symbiotes behind the A.P.C.": "Mais simbiontes atrás do A.P.C.",
    "More Symbiotes in front of the A.P.C.": "Mais simbiontes na frente do A.P.C.",
    "Clear the way for A.P.C.": "Abra caminho para o A.P.C.",
    "Return to civilians": "Volte para os civis",
}

# Tokens that must survive translation verbatim: control glyphs (~square),
# script tags (<sm_...>), printf specifiers, newlines and literal brackets.
TOKEN_RE = re.compile(
    r"~[A-Za-z0-9_]+"          # ~square, ~heavy_attack, ~updown, ...
    r"|<[^>\n]+>"             # <sm_qs_...> mission/script tags
    r"|\[[^\]\n]+\]"          # [continue], [%s]
    r"|%[sdifcT]"             # printf substitution tokens
    r"|\n|\r|\t"              # line breaks / tabs
    r"|\xa0"                  # non-breaking space
)


def mask_tokens(text):
    tokens = []

    def repl(match):
        tokens.append(match.group(0))
        return "{%d}" % (len(tokens) - 1)

    return TOKEN_RE.sub(repl, text), tokens


def restore_tokens(text, tokens):
    out = text
    for i, token in enumerate(tokens):
        placeholder = "{%d}" % i
        if placeholder not in out:
            return None
        out = out.replace(placeholder, token)
    # Any leftover placeholder means Google emitted unexpected markup.
    if re.search(r"\{\d+\}", out):
        return None
    return out


def to_latin1(text):
    """Normalise typographic punctuation and encode to single-byte Latin-1."""
    repl = {
        "\u2018": "'", "\u2019": "'", "\u201a": "'", "\u201b": "'",
        "\u201c": '"', "\u201d": '"', "\u201e": '"', "\u201f": '"',
        "\u2013": "-", "\u2014": "-", "\u2012": "-", "\u2212": "-",
        "\u2026": "...", "\u2022": "*", "\u00a0": "\xa0",
        "\u2032": "'", "\u2033": '"', "\u00ab": '"', "\u00bb": '"',
    }
    out = "".join(repl.get(ch, ch) for ch in text)
    if all(ord(ch) < 256 for ch in out):
        return out.encode("latin-1")
    # Fold any remaining accented Latin letters (e.g. Vietnamese/Polish if a
    # name slips through), then drop residual combining marks.
    folded = unicodedata.normalize("NFKD", out)
    folded = "".join(ch for ch in folded if not unicodedata.combining(ch))
    safe = []
    for ch in folded:
        if ord(ch) < 256:
            safe.append(ch)
        elif ch in "\u2018\u2019\u201c\u201d\u2013\u2014\u2026":
            safe.append(repl.get(ch, "?"))
        else:
            safe.append("?")
    return "".join(safe).encode("latin-1")


def translate_batch(texts, tries=8):
    """Translates a list of text strings; returns list of translations or raises."""
    data = urllib.parse.urlencode([("q", t) for t in texts]).encode("utf-8")
    last_err = None
    for attempt in range(tries):
        try:
            req = urllib.request.Request(
                ENDPOINT, data=data,
                headers={"User-Agent": "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36"})
            with urllib.request.urlopen(req, timeout=45) as resp:
                payload = resp.read()
            parsed = json.loads(payload.decode("utf-8"))
            if isinstance(parsed, str):
                parsed = [parsed]
            if not isinstance(parsed, list) or len(parsed) != len(texts):
                raise ValueError("unexpected translation shape: %r" % (parsed,))
            out = []
            for item in parsed:
                if isinstance(item, list):
                    # Some responses nest [translation, detected_language, ...]
                    item = item[0]
                if not isinstance(item, str):
                    raise ValueError("unexpected translation item: %r" % (item,))
                out.append(item)
            return out
        except Exception as exc:  # network/HTTP/parse error
            last_err = exc
            time.sleep(min(30.0, 1.5 * (2 ** attempt)))
    raise RuntimeError("translation request failed after %d tries: %s" % (tries, last_err))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--english-bin", required=True, help="carved GLOBALTEXT_ENGLISH .LANG blob")
    ap.add_argument("--output", required=True, help="output NUL-separated Latin-1 table")
    ap.add_argument("--cache", help="JSON cache of English -> Portuguese strings")
    ap.add_argument("--tsv", help="optional review TSV output")
    ap.add_argument("--batch", type=int, default=24)
    args = ap.parse_args()

    raw = open(args.english_bin, "rb").read()
    strings, count, lengths, _ = wos_lang.parse_lang(raw)
    if len(strings) != EXPECTED_STRINGS or count != EXPECTED_STRINGS:
        raise SystemExit("expected %d strings, parsed %d (index count %s)" %
                         (EXPECTED_STRINGS, len(strings), count))
    if not all(l == s[1] for l, s in zip(lengths, strings)):
        raise SystemExit("length table mismatch")
    english = [s[2] for s in strings]

    cache = {}
    if args.cache and os.path.exists(args.cache):
        cache = json.load(open(args.cache, encoding="utf-8"))

    # Identify strings that actually need translation: anything with at least
    # one ASCII letter after masking control tokens.
    unique = []
    seen = set()
    for text in english:
        if text in seen:
            continue
        seen.add(text)
        masked, _ = mask_tokens(text)
        if re.search(r"[A-Za-z]", masked):
            unique.append(text)
    todo = [t for t in unique if t not in cache]
    print("english strings=%d unique=%d needing translation=%d cached=%d" %
          (len(english), len(seen), len(todo), len(unique) - len(todo)))

    for start in range(0, len(todo), args.batch):
        chunk = todo[start:start + args.batch]
        masked = []
        token_sets = []
        for text in chunk:
            m, toks = mask_tokens(text)
            masked.append(m)
            token_sets.append(toks)
        results = translate_batch(masked)
        for text, toks, translated in zip(chunk, token_sets, results):
            restored = restore_tokens(translated, toks)
            if restored is None:
                # Retry this single string with a fresh request. If the placeholder
                # still cannot be restored, keep the English text (never emit broken
                # control markup).
                single = translate_batch([mask_tokens(text)[0]])[0]
                restored = restore_tokens(single, toks)
                if restored is None:
                    print("WARN: placeholder mismatch, keeping English: %r -> %r" %
                          (text, translated), file=sys.stderr)
                    restored = text
            # Google sometimes strips/loses exact uppercase style; keep short
            # all-caps tokens readable by not forcing case globally.
            cache[text] = restored
        if (start // args.batch) % 5 == 0 or start + args.batch >= len(todo):
            print("translated %d/%d" % (min(start + args.batch, len(todo)), len(todo)),
                  flush=True)
        if args.cache:
            tmp = args.cache + ".tmp"
            with open(tmp, "w", encoding="utf-8") as fh:
                json.dump(cache, fh, ensure_ascii=False)
            os.replace(tmp, args.cache)
        time.sleep(0.08)

    out_strings = []
    for idx, text in enumerate(english):
        if text in MANUAL_OVERRIDES:
            pt = MANUAL_OVERRIDES[text]
        elif text not in cache:
            pt = text
        else:
            pt = cache[text]
        # Preserve leading/trailing layout whitespace from the source (Google
        # can trim it), which some UI strings depend on.
        lead = text[:len(text) - len(text.lstrip(" \t"))]
        trail = text[len(text.rstrip(" \t")):]
        if lead and not pt.startswith(lead):
            pt = lead + pt.lstrip(" ")
        if trail and not pt.endswith(trail):
            pt = pt.rstrip(" ") + trail
        encoded = to_latin1(pt)
        if not encoded.strip(b"\n\xa0 -") and text.strip():
            encoded = text.encode("latin-1", "replace")
        if b"\x00" in encoded:
            raise SystemExit("NUL byte in translated string %d: %r" % (idx, pt))
        if len(encoded) == 0:
            raise SystemExit("empty translation at index %d (%r)" % (idx, text))
        # Token preservation check.
        src_tokens = TOKEN_RE.findall(text)
        dst_tokens = TOKEN_RE.findall(encoded.decode("latin-1"))
        missing = [t for t in src_tokens if src_tokens.count(t) > dst_tokens.count(t)]
        if missing:
            raise SystemExit("token lost at %d: %r -> %r (missing %r)" %
                             (idx, text, pt, missing))
        out_strings.append(encoded)

    blob = b"\x00".join(out_strings) + b"\x00"
    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    with open(args.output, "wb") as fh:
        fh.write(blob)
    print("wrote %s: %d strings, %d bytes, max_len=%d" %
          (args.output, len(out_strings), len(blob), max(len(s) for s in out_strings)))

    if args.tsv:
        with open(args.tsv, "w", encoding="utf-8") as fh:
            for i, (en, pt) in enumerate(zip(english, out_strings)):
                fh.write("%d\t%s\t%s\n" %
                         (i, en.replace("\t", "\\t").replace("\n", "\\n"),
                          pt.decode("latin-1").replace("\t", "\\t").replace("\n", "\\n")))
        print("wrote review TSV", args.tsv)

    if args.cache:
        with open(args.cache, "w", encoding="utf-8") as fh:
            json.dump(cache, fh, ensure_ascii=False)


if __name__ == "__main__":
    main()
