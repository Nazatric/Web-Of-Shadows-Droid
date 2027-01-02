#!/usr/bin/env python3
"""Build the embedded native-UI translation table (src/wos/ui_lang_data.inc).

Extracts the English UI string literals from src/touch/overlay.cpp and translates them
through the public Chrome-extension Google Translate endpoint for pt-BR, es, fr, de and
it. Only the port's own native Options UI uses this table; guest GLOBALTEXT strings use
the game's official packs (and src/wos/lang_ptbr.bin for pt-BR). The original game files
are never modified.

Usage:
  python3 tools/build_ui_lang.py --cache /tmp/ui_lang_cache.json
"""
import argparse
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
OVERLAY = os.path.join(ROOT, "src", "touch", "overlay.cpp")
OUTPUT = os.path.join(ROOT, "src", "wos", "ui_lang_data.inc")

LANGUAGES = [
    ("pt_br", "pt-BR"),
    ("es", "es"),
    ("fr", "fr"),
    ("de", "de"),
    ("it", "it"),
]

EXTRA_STRINGS = [
    "OPTIONS",
    "PORT OPTIONS",
    # Layout editor (some labels live in layout.cpp or are built dynamically).
    "Size:", "Opacity:", "Shown", "Hidden", "Per-Btn", "Global",
    "Grid:ON", "Grid:OFF", "Mirror", "Undo", "Reset", "Defaults", "Cancel", "SAVE",
    "Default", "Airborne", "Combat", "Wall", "Wall Combat", "Interaction", "Allies",
    "QTE", "Story",
]

# Strings whose native form is the same in every language: language picker endonyms,
# controller bumper cues, and compact physical-unit readouts.
IDENTITY_STRINGS = {
    "ENGLISH", "PORTUGUÊS (BRASIL)", "ESPAÑOL", "FRANÇAIS", "DEUTSCH", "ITALIANO",
    "LB", "RB",
    "%.0f FPS", "%.0f FPS (%.0fx2)", "%.0f FPS (%.0fx2) | %.1f ms",
    "%.0f FPS | %.1f ms", "%.0f HZ", "%.0f KB", "%.1f FPS   %.1f MS", "%.1f MB", "%llu B",
    "%u / %u (%d%%)  |  PSO %u/%u",
    "120 FPS", "30 FPS", "45 FPS", "60 FPS", "90 FPS", "FPS + MS",
}

# Short UI labels where the machine endpoint guesses the wrong part of speech or
# the wrong in-game meaning without context.
MANUAL_OVERRIDES = {
    "pt_br": {
        "GAME": "JOGO", "SAVES": "JOGOS SALVOS", "DISPLAY": "EXIBIÇÃO",
        "GRAPHICS": "GRÁFICOS", "AUDIO": "ÁUDIO", "CONTROLS": "CONTROLES",
        "TWEAKS": "AJUSTES", "MODS": "MODS", "ABOUT": "SOBRE", "EXIT": "SAIR",
        "BACK": "VOLTAR", "CLOSE": "FECHAR", "OPEN": "ABRIR", "OPTIONS": "OPÇÕES",
        "PORT OPTIONS": "OPÇÕES DO PORT", "GAME TEXT LANGUAGE": "IDIOMA DO TEXTO DO JOGO",
        "LANGUAGE": "IDIOMA", "ON": "ATIVADO", "OFF": "DESATIVADO",
        "YES": "SIM", "NO": "NÃO", "AUTO": "AUTOMÁTICO", "SELECT": "SELECIONAR",
        "SAVE": "SALVAR", "RESTART": "REINICIAR", "QUIT": "SAIR",
        "CONFIRM": "CONFIRMAR", "SELECTED": "SELECIONADO",
        "GAMEPLAY": "JOGABILIDADE", "ASSISTS": "ASSISTÊNCIAS", "CONFIG": "CONFIGURAÇÃO",
        "CATEGORIES": "CATEGORIAS", "CATEGORY": "CATEGORIA", "SCREEN": "TELA",
        "RENDERING": "RENDERIZAÇÃO", "PRESET": "PREDEFINIÇÃO",
        "GRAPHICS PRESET": "PREDEFINIÇÃO DE GRÁFICOS", "RENDERER": "RENDERIZADOR",
        "RENDERER *": "RENDERIZADOR *", "ADVANCED": "AVANÇADO", "OUTPUT": "SAÍDA",
        "FRAME PACING": "SINCRONIZAÇÃO DE QUADROS", "TOUCH CONTROLS": "CONTROLES DE TOQUE",
        "SESSION": "SESSÃO", "APPLICATION": "APLICATIVO", "PROJECT": "PROJETO",
        "VERSION": "VERSÃO", "STORAGE": "ARMAZENAMENTO", "AUTOSAVE DATA": "DADOS DO AUTOSAVE",
        "SAVE FILES": "ARQUIVOS DE SAVE", "SECURITY NOTICE": "AVISO DE SEGURANÇA",
        "PORT SETTINGS": "CONFIGURAÇÕES DO PORT", "GUEST STATE": "ESTADO DO JOGO",
        "CACHE": "CACHE", "GPU DRIVER *": "DRIVER DE GPU *",
        "DRIVER SELECTION *": "SELEÇÃO DE DRIVER *", "ACTIVE GPU DRIVER": "DRIVER DE GPU ATIVO",
        "SYSTEM DEFAULT": "PADRÃO DO SISTEMA", "ANTI-ALIASING & FILTERING": "ANTI-ALIASING E FILTRAGEM",
        "XENOS PIPELINE": "PIPELINE XENOS", "SURROUND MIX": "MIXAGEM SURROUND",
        "SURROUND CHANNELS": "CANAIS SURROUND", "CONTROLLER": "CONTROLADOR", "TIMING": "TEMPO",
        "SAVE SETTINGS TO CONFIG": "SALVAR CONFIGURAÇÕES", "CLOSE OPTIONS MENU": "FECHAR MENU DE OPÇÕES",
        "RESTART APPLICATION": "REINICIAR APLICATIVO", "QUIT TO ANDROID": "SAIR PARA O ANDROID",
        "CHECK FOR UPDATES": "VERIFICAR ATUALIZAÇÕES", "CHECK": "VERIFICAR", "RESCAN": "REEXAMINAR",
        "OPEN GITHUB": "ABRIR GITHUB", "OPEN DISCORD": "ABRIR DISCORD", "PRESS AGAIN": "PRESSIONE NOVAMENTE",
        "CUSTOM": "PERSONALIZADO", "UNSUPPORTED": "NÃO SUPORTADO", "BALANCED": "EQUILIBRADO",
        "QUALITY": "QUALIDADE", "FAST": "RÁPIDO", "CONSOLE": "CONSOLE", "HIGH": "ALTO",
        "LOW (1024)": "BAIXO (1024)", "MED (2048)": "MÉDIO (2048)", "HIGH (4096)": "ALTO (4096)",
        "NATIVE (PANEL)": "NATIVO (PAINEL)", "NATIVE VULKAN (APPLIES ON RESTART)": "VULKAN NATIVO (APÓS REINICIAR)",
        "NATIVE VULKAN (FAST)": "VULKAN NATIVO (RÁPIDO)", "XENOS (APPLIES ON RESTART)": "XENOS (APÓS REINICIAR)",
        "XENOS (COMPAT)": "XENOS (COMPAT.)", "AUTO (SYSTEM)": "AUTOMÁTICO (SISTEMA)",
        "AUTO (ON TOUCH)": "AUTO (NO TOQUE)", "AUTO (SUIT)": "AUTO (TRAJE)",
        "16:9 CLASSIC": "16:9 CLÁSSICO", "ULTRAWIDE HOR+": "ULTRAWIDE HOR+",
        "STRETCH FILL": "ESTICAR PARA PREENCHER", "FRAME GEN": "GERAÇÃO DE QUADROS",
        "MOTION BLUR": "DESFOQUE DE MOVIMENTO", "FPS LIMIT": "LIMITE DE FPS",
        "FPS COUNTER STYLE": "ESTILO DO CONTADOR DE FPS", "RESOLUTION SCALE": "ESCALA DE RESOLUÇÃO",
        "INTERNAL RESOLUTION *": "RESOLUÇÃO INTERNA *", "IN-GAME BRIGHTNESS": "BRILHO NO JOGO",
        "CONTROLLER VIBRATION": "VIBRAÇÃO DO CONTROLADOR", "EASY WEB SWINGING": "BALANÇO FÁCIL",
        "AUTO-SPRINT ON STICK RIM": "SPRINT AUTOMÁTICO NA BORDA DO STICK",
        "ON-SCREEN TOUCH CONTROLS": "CONTROLES DE TOQUE NA TELA", "CUSTOMIZE LAYOUT": "PERSONALIZAR LAYOUT",
        "LEFT STICK VISIBILITY": "VISIBILIDADE DO STICK ESQUERDO",
        "CAMERA SWIPE SENSITIVITY": "SENSIBILIDADE DE GIRO DA CÂMERA", "INVERT CAMERA Y": "INVERTER CÂMERA Y",
        "SMART IDLE DIMMING": "ESCURECER QUANDO INATIVO", "AUTO-HIDE IDLE CONTROLS": "OCULTAR CONTROLES INATIVOS",
        "SWING BOOST ASSIST": "AUXÍLIO DE IMPULSO NO BALANÇO", "HAPTICS": "VIBRAÇÃO TÁTIL",
        "GLOBAL OPACITY": "OPACIDADE GLOBAL", "GLOBAL CONTROL SIZE": "TAMANHO GLOBAL DOS CONTROLES",
        "LEFT STICK DEADZONE": "ZONA MORTA DO STICK ESQUERDO", "SMART CONTEXT ICONS": "ÍCONES CONTEXTUAIS",
        "STICK DEADZONE PRE-COMP": "PRÉ-COMPENSAÇÃO DA ZONA MORTA", "LEFT STICK CURVE": "CURVA DO STICK ESQUERDO",
        "SWING CAMERA SENSITIVITY": "SENSIBILIDADE DA CÂMERA NO BALANÇO",
        "DOUBLE-TAP RECENTER CAM": "TOQUE DUPLO PARA CENTRALIZAR CÂMERA",
        "QTE HIGHLIGHT PULSE": "PULSO DE DESTAQUE DO QTE", "QTE CHORD BRIDGE": "PONTE DE QTE DUPLO",
        "QTE STICK ROTATE ASSIST": "AUXÍLIO DE ROTAÇÃO DO STICK EM QTE",
        "SPECIAL ATTACK WHEEL": "RODA DE ATAQUES ESPECIAIS", "ICON PACK THEME": "TEMA DOS ÍCONES",
        "DEVELOPER DIAGNOSTICS": "DIAGNÓSTICOS DO DESENVOLVEDOR", "SHADOW QUALITY *": "QUALIDADE DAS SOMBRAS *",
        "SMOOTHER SHADOWS *": "SOMBRAS MAIS SUAVES *", "FAST HDR LIGHTING *": "ILUMINAÇÃO HDR RÁPIDA *",
        "DYNAMIC SHADING (VRS)": "SOMBREAMENTO DINÂMICO (VRS)",
        "SECONDARY VIEW QUALITY": "QUALIDADE DA VISÃO SECUNDÁRIA",
        "EDGE SMOOTHING (MSAA)": "SUAVIZAÇÃO DE BORDAS (MSAA)",
        "SOFT EDGE FILTER (FXAA)": "FILTRO SUAVE DE BORDAS (FXAA)",
        "TEXTURE CLARITY": "NITIDEZ DAS TEXTURAS", "ANISOTROPIC FILTERING": "FILTRAGEM ANISOTRÓPICA",
        "POST-PROCESS AA": "AA DE PÓS-PROCESSAMENTO", "ASYNC SHADER COMPILE": "COMPILAÇÃO ASSÍNCRONA DE SHADERS",
        "OCCLUSION QUERIES": "CONSULTAS DE OCLUSÃO", "MAILBOX PRESENT": "APRESENTAÇÃO MAILBOX",
        "SWAPCHAIN DITHERING": "DITHERING DA SWAPCHAIN", "16-BIT GAMMA TARGET *": "ALVO GAMA DE 16 BITS *",
        "MUTE ALL AUDIO": "SILENCIAR TODO O ÁUDIO", "MUTE WHEN UNFOCUSED": "SILENCIAR EM SEGUNDO PLANO",
        "MASTER GAIN": "GANHO PRINCIPAL", "CENTER CHANNEL": "CANAL CENTRAL", "LFE CHANNEL": "CANAL LFE",
        "PEAK SILENCE THRESHOLD": "LIMITE DE SILÊNCIO", "FORCE STEREO OUTPUT *": "FORÇAR SAÍDA ESTÉREO *",
        "FG QUALITY": "QUALIDADE DA GERAÇÃO DE QUADROS", "PRECISE": "PRECISO", "FIXED": "FIXO",
        "LINEAR": "LINEAR", "SYMBIOTE (RED)": "SIMBIONTE (VERMELHO)", "CLASSIC (BLUE)": "CLÁSSICO (AZUL)",
        "RED PATH": "CAMINHO VERMELHO", "BLACK PATH": "CAMINHO NEGRO", "BOTH": "AMBOS",
        "TAP": "TOQUE", "NAVIGATE / ADJUST": "NAVEGAR / AJUSTAR",
        "GAME TEXT LANGUAGE CHANGES APPLY AFTER RELAUNCH.":
            "A MUDANÇA DO IDIOMA DO TEXTO DO JOGO É APLICADA APÓS REINICIAR.",
        "PORT MENU LANGUAGE APPLIES IMMEDIATELY. GAME TEXT APPLIES AFTER RELAUNCH.":
            "O IDIOMA DO MENU DO PORT É APLICADO NA HORA. O TEXTO DO JOGO APÓS REINICIAR.",
        "Language used for all game text; applies after relaunch.":
            "Idioma usado em todo o texto do jogo; aplicado após reiniciar.",
        "Language used by the port Options menu and all game text. The port menu updates immediately; game text applies after relaunch.":
            "Idioma do menu de opções do port e de todo o texto do jogo. O menu do port muda na hora; o texto do jogo após reiniciar.",
    },
    "es": {
        "GAME": "JUEGO", "SAVES": "PARTIDAS", "DISPLAY": "PANTALLA",
        "GRAPHICS": "GRÁFICOS", "AUDIO": "AUDIO", "CONTROLS": "CONTROLES",
        "TWEAKS": "AJUSTES", "MODS": "MODS", "ABOUT": "ACERCA DE", "EXIT": "SALIR",
        "BACK": "ATRÁS", "CLOSE": "CERRAR", "OPEN": "ABRIR", "OPTIONS": "OPCIONES",
        "PORT OPTIONS": "OPCIONES DEL PORT", "GAME TEXT LANGUAGE": "IDIOMA DEL TEXTO DEL JUEGO",
        "LANGUAGE": "IDIOMA", "ON": "ACTIVADO", "OFF": "DESACTIVADO",
        "YES": "SÍ", "NO": "NO", "AUTO": "AUTOMÁTICO", "SELECT": "SELECCIONAR",
        "SAVE": "GUARDAR", "RESTART": "REINICIAR", "QUIT": "SALIR",
        "CONFIRM": "CONFIRMAR", "SELECTED": "SELECCIONADO",
        "GAMEPLAY": "JUGABILIDAD", "ASSISTS": "ASISTENCIAS", "CONFIG": "CONFIGURACIÓN",
        "CATEGORIES": "CATEGORÍAS", "CATEGORY": "CATEGORÍA", "SCREEN": "PANTALLA",
        "RENDERING": "RENDERIZADO", "PRESET": "AJUSTE PREVIO", "GRAPHICS PRESET": "AJUSTE DE GRÁFICOS",
        "RENDERER": "MOTOR GRÁFICO", "RENDERER *": "MOTOR GRÁFICO *", "ADVANCED": "AVANZADO",
        "OUTPUT": "SALIDA", "FRAME PACING": "SINCRONIZACIÓN DE FOTOGRAMAS",
        "TOUCH CONTROLS": "CONTROLES TÁCTILES", "SESSION": "SESIÓN", "APPLICATION": "APLICACIÓN",
        "PROJECT": "PROYECTO", "VERSION": "VERSIÓN", "STORAGE": "ALMACENAMIENTO",
        "AUTOSAVE DATA": "DATOS DE AUTOGUARDADO", "SAVE FILES": "ARCHIVOS DE PARTIDA",
        "SECURITY NOTICE": "AVISO DE SEGURIDAD", "PORT SETTINGS": "AJUSTES DEL PORT",
        "GUEST STATE": "ESTADO DEL JUEGO", "GPU DRIVER *": "CONTROLADOR DE GPU *",
        "DRIVER SELECTION *": "SELECCIÓN DE CONTROLADOR *", "ACTIVE GPU DRIVER": "CONTROLADOR DE GPU ACTIVO",
        "SYSTEM DEFAULT": "PREDETERMINADO DEL SISTEMA",
        "ANTI-ALIASING & FILTERING": "ANTI-ALIASING Y FILTRADO", "XENOS PIPELINE": "CANALIZACIÓN XENOS",
        "SURROUND MIX": "MEZCLA ENVOLVENTE", "SURROUND CHANNELS": "CANALES ENVOLVENTES",
        "CONTROLLER": "MANDO", "TIMING": "TIEMPOS", "SAVE SETTINGS TO CONFIG": "GUARDAR AJUSTES",
        "CLOSE OPTIONS MENU": "CERRAR MENÚ DE OPCIONES", "RESTART APPLICATION": "REINICIAR APLICACIÓN",
        "QUIT TO ANDROID": "SALIR A ANDROID", "CHECK FOR UPDATES": "BUSCAR ACTUALIZACIONES",
        "CHECK": "COMPROBAR", "RESCAN": "REEXPLORAR", "OPEN GITHUB": "ABRIR GITHUB",
        "OPEN DISCORD": "ABRIR DISCORD", "PRESS AGAIN": "PULSA OTRA VEZ", "CUSTOM": "PERSONALIZADO",
        "UNSUPPORTED": "NO COMPATIBLE", "BALANCED": "EQUILIBRADO", "QUALITY": "CALIDAD",
        "FAST": "RÁPIDO", "CONSOLE": "CONSOLA", "HIGH": "ALTO", "NATIVE (PANEL)": "NATIVO (PANEL)",
        "FRAME GEN": "GENERACIÓN DE FOTOGRAMAS", "MOTION BLUR": "DESENFOQUE DE MOVIMIENTO",
        "CONTROLLER VIBRATION": "VIBRACIÓN DEL MANDO", "EASY WEB SWINGING": "COLUMPIO FÁCIL",
        "ON-SCREEN TOUCH CONTROLS": "CONTROLES TÁCTILES EN PANTALLA",
        "CUSTOMIZE LAYOUT": "PERSONALIZAR DISEÑO", "HAPTICS": "VIBRACIÓN TÁCTIL",
        "GLOBAL OPACITY": "OPACIDAD GLOBAL", "GLOBAL CONTROL SIZE": "TAMAÑO GLOBAL DE CONTROLES",
        "DEVELOPER DIAGNOSTICS": "DIAGNÓSTICOS DEL DESARROLLADOR",
        "GAME TEXT LANGUAGE CHANGES APPLY AFTER RELAUNCH.":
            "EL CAMBIO DE IDIOMA DEL TEXTO DEL JUEGO SE APLICA TRAS REINICIAR.",
        "PORT MENU LANGUAGE APPLIES IMMEDIATELY. GAME TEXT APPLIES AFTER RELAUNCH.":
            "EL IDIOMA DEL MENÚ DEL PORT SE APLICA AHORA. EL TEXTO DEL JUEGO TRAS REINICIAR.",
        "Language used for all game text; applies after relaunch.":
            "Idioma usado para todo el texto del juego; se aplica tras reiniciar.",
        "Language used by the port Options menu and all game text. The port menu updates immediately; game text applies after relaunch.":
            "Idioma del menú de opciones del port y de todo el texto del juego. El menú del port cambia al instante; el texto del juego tras reiniciar.",
    },
    "fr": {
        "GAME": "JEU", "SAVES": "SAUVEGARDES", "DISPLAY": "AFFICHAGE",
        "GRAPHICS": "GRAPHIQUES", "AUDIO": "AUDIO", "CONTROLS": "CONTRÔLES",
        "TWEAKS": "RÉGLAGES", "MODS": "MODS", "ABOUT": "À PROPOS", "EXIT": "QUITTER",
        "BACK": "RETOUR", "CLOSE": "FERMER", "OPEN": "OUVRIR", "OPTIONS": "OPTIONS",
        "PORT OPTIONS": "OPTIONS DU PORT", "GAME TEXT LANGUAGE": "LANGUE DU TEXTE DU JEU",
        "LANGUAGE": "LANGUE", "ON": "ACTIVÉ", "OFF": "DÉSACTIVÉ",
        "YES": "OUI", "NO": "NON", "AUTO": "AUTO", "SELECT": "SÉLECTIONNER",
        "SAVE": "ENREGISTRER", "RESTART": "REDÉMARRER", "QUIT": "QUITTER",
        "CONFIRM": "CONFIRMER", "SELECTED": "SÉLECTIONNÉ",
        "GAMEPLAY": "JOUABILITÉ", "ASSISTS": "AIDES", "CONFIG": "CONFIGURATION",
        "CATEGORIES": "CATÉGORIES", "CATEGORY": "CATÉGORIE", "SCREEN": "ÉCRAN",
        "RENDERING": "RENDU", "PRESET": "PRÉRÉGLAGE", "GRAPHICS PRESET": "PRÉRÉGLAGE GRAPHIQUE",
        "RENDERER": "MOTEUR DE RENDU", "RENDERER *": "MOTEUR DE RENDU *", "ADVANCED": "AVANCÉ",
        "OUTPUT": "SORTIE", "FRAME PACING": "RYTHME DES IMAGES",
        "TOUCH CONTROLS": "COMMANDES TACTILES", "SESSION": "SESSION", "APPLICATION": "APPLICATION",
        "PROJECT": "PROJET", "VERSION": "VERSION", "STORAGE": "STOCKAGE",
        "AUTOSAVE DATA": "DONNÉES DE SAUVEGARDE AUTO", "SAVE FILES": "FICHIERS DE SAUVEGARDE",
        "SECURITY NOTICE": "AVIS DE SÉCURITÉ", "PORT SETTINGS": "PARAMÈTRES DU PORT",
        "GUEST STATE": "ÉTAT DU JEU", "GPU DRIVER *": "PILOTE GPU *",
        "DRIVER SELECTION *": "SÉLECTION DU PILOTE *", "ACTIVE GPU DRIVER": "PILOTE GPU ACTIF",
        "SYSTEM DEFAULT": "PILOTE SYSTÈME", "ANTI-ALIASING & FILTERING": "ANTI-ALIASING ET FILTRAGE",
        "XENOS PIPELINE": "PIPELINE XENOS", "SURROUND MIX": "MIXAGE SURROUND",
        "SURROUND CHANNELS": "CANAUX SURROUND", "CONTROLLER": "MANETTE", "TIMING": "TIMING",
        "SAVE SETTINGS TO CONFIG": "ENREGISTRER LES PARAMÈTRES", "CLOSE OPTIONS MENU": "FERMER LE MENU OPTIONS",
        "RESTART APPLICATION": "REDÉMARRER L'APPLICATION", "QUIT TO ANDROID": "QUITTER VERS ANDROID",
        "CHECK FOR UPDATES": "RECHERCHER DES MISES À JOUR", "CHECK": "VÉRIFIER", "RESCAN": "ANALYSER",
        "OPEN GITHUB": "OUVRIR GITHUB", "OPEN DISCORD": "OUVRIR DISCORD",
        "PRESS AGAIN": "APPUYEZ À NOUVEAU", "CUSTOM": "PERSONNALISÉ",
        "UNSUPPORTED": "NON PRIS EN CHARGE", "BALANCED": "ÉQUILIBRÉ", "QUALITY": "QUALITÉ",
        "FAST": "RAPIDE", "CONSOLE": "CONSOLE", "HIGH": "ÉLEVÉ", "NATIVE (PANEL)": "NATIF (DALLE)",
        "FRAME GEN": "GÉNÉRATION D'IMAGES", "MOTION BLUR": "FLOU DE MOUVEMENT",
        "CONTROLLER VIBRATION": "VIBRATION DE LA MANETTE", "EASY WEB SWINGING": "BALANCEMENT FACILE",
        "ON-SCREEN TOUCH CONTROLS": "COMMANDES TACTILES À L'ÉCRAN",
        "CUSTOMIZE LAYOUT": "PERSONNALISER LA DISPOSITION", "HAPTICS": "RETOUR HAPTIQUE",
        "GLOBAL OPACITY": "OPACITÉ GLOBALE", "GLOBAL CONTROL SIZE": "TAILLE GLOBALE DES COMMANDES",
        "DEVELOPER DIAGNOSTICS": "DIAGNOSTICS DÉVELOPPEUR",
        "GAME TEXT LANGUAGE CHANGES APPLY AFTER RELAUNCH.":
            "LE CHANGEMENT DE LANGUE DU TEXTE DU JEU S'APPLIQUE APRÈS REDÉMARRAGE.",
        "PORT MENU LANGUAGE APPLIES IMMEDIATELY. GAME TEXT APPLIES AFTER RELAUNCH.":
            "LA LANGUE DU MENU DU PORT S'APPLIQUE IMMÉDIATEMENT. LE TEXTE DU JEU APRÈS REDÉMARRAGE.",
        "Language used for all game text; applies after relaunch.":
            "Langue utilisée pour tout le texte du jeu ; appliquée après redémarrage.",
        "Language used by the port Options menu and all game text. The port menu updates immediately; game text applies after relaunch.":
            "Langue du menu des options du port et de tout le texte du jeu. Le menu du port change immédiatement ; le texte du jeu après redémarrage.",
    },
    "de": {
        "GAME": "SPIEL", "SAVES": "SPIELSTÄNDE", "DISPLAY": "ANZEIGE",
        "GRAPHICS": "GRAFIK", "AUDIO": "AUDIO", "CONTROLS": "STEUERUNG",
        "TWEAKS": "FEINABSTIMMUNG", "MODS": "MODS", "ABOUT": "ÜBER", "EXIT": "BEENDEN",
        "BACK": "ZURÜCK", "CLOSE": "SCHLIESSEN", "OPEN": "ÖFFNEN", "OPTIONS": "OPTIONEN",
        "PORT OPTIONS": "PORT-OPTIONEN", "GAME TEXT LANGUAGE": "SPRACHE DES SPIELTEXTS",
        "LANGUAGE": "SPRACHE", "ON": "AN", "OFF": "AUS",
        "YES": "JA", "NO": "NEIN", "AUTO": "AUTO", "SELECT": "AUSWÄHLEN",
        "SAVE": "SPEICHERN", "RESTART": "NEU STARTEN", "QUIT": "BEENDEN",
        "CONFIRM": "BESTÄTIGEN", "SELECTED": "AUSGEWÄHLT",
        "GAMEPLAY": "SPIELABLAUF", "ASSISTS": "HILFEN", "CONFIG": "KONFIGURATION",
        "CATEGORIES": "KATEGORIEN", "CATEGORY": "KATEGORIE", "SCREEN": "BILDSCHIRM",
        "RENDERING": "RENDERN", "PRESET": "VOREINSTELLUNG", "GRAPHICS PRESET": "GRAFIK-VOREINSTELLUNG",
        "RENDERER": "RENDERER", "RENDERER *": "RENDERER *", "ADVANCED": "ERWEITERT",
        "OUTPUT": "AUSGABE", "FRAME PACING": "BILDRATEN-STEUERUNG",
        "TOUCH CONTROLS": "TOUCH-STEUERUNG", "SESSION": "SITZUNG", "APPLICATION": "ANWENDUNG",
        "PROJECT": "PROJEKT", "VERSION": "VERSION", "STORAGE": "SPEICHER",
        "AUTOSAVE DATA": "AUTOSPEICHER-DATEN", "SAVE FILES": "SPEICHERDATEIEN",
        "SECURITY NOTICE": "SICHERHEITSHINWEIS", "PORT SETTINGS": "PORT-EINSTELLUNGEN",
        "GUEST STATE": "SPIELZUSTAND", "GPU DRIVER *": "GPU-TREIBER *",
        "DRIVER SELECTION *": "TREIBERAUSWAHL *", "ACTIVE GPU DRIVER": "AKTIVER GPU-TREIBER",
        "SYSTEM DEFAULT": "SYSTEMSTANDARD", "ANTI-ALIASING & FILTERING": "ANTI-ALIASING & FILTERUNG",
        "XENOS PIPELINE": "XENOS-PIPELINE", "SURROUND MIX": "SURROUND-MISCHUNG",
        "SURROUND CHANNELS": "SURROUND-KANÄLE", "CONTROLLER": "CONTROLLER", "TIMING": "TIMING",
        "SAVE SETTINGS TO CONFIG": "EINSTELLUNGEN SPEICHERN", "CLOSE OPTIONS MENU": "OPTIONENMENÜ SCHLIESSEN",
        "RESTART APPLICATION": "ANWENDUNG NEU STARTEN", "QUIT TO ANDROID": "ZU ANDROID BEENDEN",
        "CHECK FOR UPDATES": "NACH UPDATES SUCHEN", "CHECK": "PRÜFEN", "RESCAN": "NEU SCANNEN",
        "OPEN GITHUB": "GITHUB ÖFFNEN", "OPEN DISCORD": "DISCORD ÖFFNEN",
        "PRESS AGAIN": "ERNEUT DRÜCKEN", "CUSTOM": "BENUTZERDEFINIERT",
        "UNSUPPORTED": "NICHT UNTERSTÜTZT", "BALANCED": "AUSGEGLICHEN", "QUALITY": "QUALITÄT",
        "FAST": "SCHNELL", "CONSOLE": "KONSOLE", "HIGH": "HOCH", "NATIVE (PANEL)": "NATIV (PANEL)",
        "FRAME GEN": "BILDERZEUGUNG", "MOTION BLUR": "BEWEGUNGSUNSCHÄRFE",
        "CONTROLLER VIBRATION": "CONTROLLER-VIBRATION", "EASY WEB SWINGING": "EINFACHES SCHWINGEN",
        "ON-SCREEN TOUCH CONTROLS": "TOUCH-STEUERUNG AUF DEM BILDSCHIRM",
        "CUSTOMIZE LAYOUT": "LAYOUT ANPASSEN", "HAPTICS": "HAPTIK",
        "GLOBAL OPACITY": "GLOBALE DECKKRAFT", "GLOBAL CONTROL SIZE": "GLOBALE STEUERUNGSGRÖSSE",
        "DEVELOPER DIAGNOSTICS": "ENTWICKLERDIAGNOSE",
        "GAME TEXT LANGUAGE CHANGES APPLY AFTER RELAUNCH.":
            "DIE ÄNDERUNG DER SPRACHE DES SPIELTEXTS WIRD NACH DEM NEUSTART ÜBERNOMMEN.",
        "PORT MENU LANGUAGE APPLIES IMMEDIATELY. GAME TEXT APPLIES AFTER RELAUNCH.":
            "DIE SPRACHE DES PORT-MENÜS WIRD SOFORT ÜBERNOMMEN. SPIELTEXT NACH DEM NEUSTART.",
        "Language used for all game text; applies after relaunch.":
            "Sprache für den gesamten Spieltext; wird nach dem Neustart übernommen.",
        "Language used by the port Options menu and all game text. The port menu updates immediately; game text applies after relaunch.":
            "Sprache des Port-Optionsmenüs und des gesamten Spieltexts. Das Port-Menü ändert sich sofort; der Spieltext nach dem Neustart.",
    },
    "it": {
        "GAME": "GIOCO", "SAVES": "SALVATAGGI", "DISPLAY": "SCHERMO",
        "GRAPHICS": "GRAFICA", "AUDIO": "AUDIO", "CONTROLS": "COMANDI",
        "TWEAKS": "REGOLAZIONI", "MODS": "MODS", "ABOUT": "INFORMAZIONI", "EXIT": "ESCI",
        "BACK": "INDIETRO", "CLOSE": "CHIUDI", "OPEN": "APRI", "OPTIONS": "OPZIONI",
        "PORT OPTIONS": "OPZIONI DEL PORT", "GAME TEXT LANGUAGE": "LINGUA DEL TESTO DI GIOCO",
        "LANGUAGE": "LINGUA", "ON": "ATTIVO", "OFF": "DISATTIVATO",
        "YES": "SÌ", "NO": "NO", "AUTO": "AUTOMATICO", "SELECT": "SELEZIONA",
        "SAVE": "SALVA", "RESTART": "RIAVVIA", "QUIT": "ESCI",
        "CONFIRM": "CONFERMA", "SELECTED": "SELEZIONATO",
        "GAMEPLAY": "GIOCABILITÀ", "ASSISTS": "ASSISTENZA", "CONFIG": "CONFIGURAZIONE",
        "CATEGORIES": "CATEGORIE", "CATEGORY": "CATEGORIA", "SCREEN": "SCHERMO",
        "RENDERING": "RENDERING", "PRESET": "PROFILO", "GRAPHICS PRESET": "PROFILO GRAFICO",
        "RENDERER": "RENDERER", "RENDERER *": "RENDERER *", "ADVANCED": "AVANZATE",
        "OUTPUT": "USCITA", "FRAME PACING": "RITMO FOTOGRAMMI",
        "TOUCH CONTROLS": "CONTROLLI TOUCH", "SESSION": "SESSIONE", "APPLICATION": "APPLICAZIONE",
        "PROJECT": "PROGETTO", "VERSION": "VERSIONE", "STORAGE": "ARCHIVIAZIONE",
        "AUTOSAVE DATA": "DATI SALVATAGGIO AUTOMATICO", "SAVE FILES": "FILE DI SALVATAGGIO",
        "SECURITY NOTICE": "AVVISO DI SICUREZZA", "PORT SETTINGS": "IMPOSTAZIONI DEL PORT",
        "GUEST STATE": "STATO DEL GIOCO", "GPU DRIVER *": "DRIVER GPU *",
        "DRIVER SELECTION *": "SELEZIONE DRIVER *", "ACTIVE GPU DRIVER": "DRIVER GPU ATTIVO",
        "SYSTEM DEFAULT": "PREDEFINITO DI SISTEMA", "ANTI-ALIASING & FILTERING": "ANTI-ALIASING E FILTRAGGIO",
        "XENOS PIPELINE": "PIPELINE XENOS", "SURROUND MIX": "MIX SURROUND",
        "SURROUND CHANNELS": "CANALI SURROUND", "CONTROLLER": "CONTROLLER", "TIMING": "TEMPI",
        "SAVE SETTINGS TO CONFIG": "SALVA IMPOSTAZIONI", "CLOSE OPTIONS MENU": "CHIUDI MENU OPZIONI",
        "RESTART APPLICATION": "RIAVVIA APPLICAZIONE", "QUIT TO ANDROID": "ESCI SU ANDROID",
        "CHECK FOR UPDATES": "CONTROLLA AGGIORNAMENTI", "CHECK": "CONTROLLA", "RESCAN": "RIPETI SCANSIONE",
        "OPEN GITHUB": "APRI GITHUB", "OPEN DISCORD": "APRI DISCORD",
        "PRESS AGAIN": "PREMI DI NUOVO", "CUSTOM": "PERSONALIZZATO",
        "UNSUPPORTED": "NON SUPPORTATO", "BALANCED": "BILANCIATO", "QUALITY": "QUALITÀ",
        "FAST": "VELOCE", "CONSOLE": "CONSOLE", "HIGH": "ALTO", "NATIVE (PANEL)": "NATIVO (PANNELLO)",
        "FRAME GEN": "GENERAZIONE FOTOGRAMMI", "MOTION BLUR": "SFOCATURA MOVIMENTO",
        "CONTROLLER VIBRATION": "VIBRAZIONE CONTROLLER", "EASY WEB SWINGING": "OSCILLAZIONE FACILE",
        "ON-SCREEN TOUCH CONTROLS": "CONTROLLI TOUCH SU SCHERMO",
        "CUSTOMIZE LAYOUT": "PERSONALIZZA LAYOUT", "HAPTICS": "VIBRAZIONE TATTILE",
        "GLOBAL OPACITY": "OPACITÀ GLOBALE", "GLOBAL CONTROL SIZE": "DIMENSIONE GLOBALE CONTROLLI",
        "DEVELOPER DIAGNOSTICS": "DIAGNOSTICA SVILUPPATORE",
        "GAME TEXT LANGUAGE CHANGES APPLY AFTER RELAUNCH.":
            "LA MODIFICA DELLA LINGUA DEL TESTO DI GIOCO SI APPLICA DOPO IL RIAVVIO.",
        "PORT MENU LANGUAGE APPLIES IMMEDIATELY. GAME TEXT APPLIES AFTER RELAUNCH.":
            "LA LINGUA DEL MENU DEL PORT SI APPLICA SUBITO. IL TESTO DI GIOCO DOPO IL RIAVVIO.",
        "Language used for all game text; applies after relaunch.":
            "Lingua usata per tutto il testo di gioco; si applica dopo il riavvio.",
        "Language used by the port Options menu and all game text. The port menu updates immediately; game text applies after relaunch.":
            "Lingua del menu opzioni del port e di tutto il testo di gioco. Il menu del port cambia subito; il testo di gioco dopo il riavvio.",
    },
}

# Extra post-edits for short game/touch labels and the French strings that the machine
# endpoint sometimes returns empty for.
MANUAL_OVERRIDES["pt_br"].update({
    "ALWAYS FAINT": "SEMPRE ESMAECIDO",
    "GRASP": "AGARRAR",
    "STRIKE": "GOLPE",
    "TAP": "TOQUE",
    "MASH": "MARTELAR",
    "LOCK": "BLOQUEAR",
    "LOVE": "AMOR",
    "LOOK": "OLHAR",
    "WEB SHOT": "TIRO DE TEIA",
    "NATIVE VULKAN (FAST)": "VULKAN NATIVO (RÁPIDO)",
    "SWAPCHAIN DITHERING": "DITHERING DA SWAPCHAIN",
})
MANUAL_OVERRIDES["es"].update({
    "ALWAYS FAINT": "SIEMPRE ATENUADO",
    "GRASP": "AGARRAR",
    "STRIKE": "GOLPE",
    "TAP": "TOCAR",
    "MASH": "MACHACAR",
    "LOCK": "BLOQUEAR",
    "LOOK": "MIRAR",
    "WEB SHOT": "DISPARO DE TELARAÑA",
    "NATIVE VULKAN (FAST)": "VULKAN NATIVO (RÁPIDO)",
    "DOUBLE-TAP RECENTER CAM": "DOBLE TOQUE PARA CENTRAR CÁMARA",
    "AUTO-SPRINT ON STICK RIM": "SPRINT AUTOMÁTICO EN EL BORDE DEL STICK",
    "GUEST LEFT STICK DEADZONE": "ZONA MUERTA DEL STICK IZQUIERDO DEL JUEGO",
    "GUEST RIGHT STICK DEADZONE": "ZONA MUERTA DEL STICK DERECHO DEL JUEGO",
    "STICK DEADZONE PRE-COMP": "PRECOMPENSACIÓN DE ZONA MUERTA DEL STICK",
    "QTE STICK ROTATE ASSIST": "AYUDA DE ROTACIÓN DEL STICK EN QTE",
})
MANUAL_OVERRIDES["fr"].update({
    "ALWAYS FAINT": "TOUJOURS ESTOMPÉ",
    "GRASP": "AGRIPPER",
    "STRIKE": "FRAPPER",
    "TAP": "TOUCHER",
    "MASH": "MARTELER",
    "LOCK": "VERROUILLER",
    "LOOK": "REGARDER",
    "NATIVE VULKAN (FAST)": "VULKAN NATIF (RAPIDE)",
    "Camera speed while web-swinging.":
        "Vitesse de la caméra lors des balancements à la toile.",
    "Center channel output level.": "Niveau de sortie du canal central.",
    "Checking GitHub Releases...": "Vérification des versions GitHub...",
    "Climb / Wall Run — Sprint along walls & poles":
        "Grimper / Courir aux murs — Sprintez le long des murs et poteaux",
    "Close this menu and return to the game.":
        "Fermez ce menu et retournez au jeu.",
    "QTE CHORD BRIDGE": "PONT D'ACCORDS QTE",
    "LEFT STICK DEADZONE": "ZONE MORTE DU STICK GAUCHE",
    "LEFT STICK CURVE": "COURBE DU STICK GAUCHE",
    "LEFT STICK VISIBILITY": "VISIBILITÉ DU STICK GAUCHE",
    "DOUBLE-TAP RECENTER CAM": "DOUBLE-TOUCHE POUR RECENTRER LA CAMÉRA",
    "OCCLUSION QUERIES": "REQUÊTES D'OCCLUSION",
    "MANY": "BEAUCOUP",
})
MANUAL_OVERRIDES["de"].update({
    "ALWAYS FAINT": "IMMER ABGESCHWÄCHT",
    "GRASP": "GREIFEN",
    "STRIKE": "SCHLAG",
    "TAP": "TIPPEN",
    "MASH": "HAMMERN",
    "LOCK": "SPERREN",
    "LOOK": "SEHEN",
    "WEB SHOT": "WEB-SCHUSS",
    "NATIVE VULKAN (FAST)": "NATIVES VULKAN (SCHNELL)",
    "AUTO-HIDE IDLE CONTROLS": "INAKTIVE STEUERUNG AUSBLENDEN",
    "GUEST LEFT STICK DEADZONE": "TOTE ZONE DES LINKEN STICKS (SPIEL)",
    "GUEST RIGHT STICK DEADZONE": "TOTE ZONE DES RECHTEN STICKS (SPIEL)",
})
MANUAL_OVERRIDES["it"].update({
    "ALWAYS FAINT": "SEMPRE ATTENUATO",
    "GRASP": "AFFERRARE",
    "STRIKE": "COLPO",
    "TAP": "TOCCA",
    "MASH": "MARTELLARE",
    "LOCK": "BLOCCA",
    "LOOK": "GUARDARE",
    "IDLE": "INATTIVO",
    "WEB SHOT": "TIRO DI TEIA",
    "NATIVE VULKAN (FAST)": "VULKAN NATIVO (VELOCE)",
    "DOUBLE-TAP RECENTER CAM": "DOPPIO TOCCO PER RICENTRARE LA CAMERA",
    "SWAPCHAIN DITHERING": "DITHERING DELLA SWAPCHAIN",
    "OCCLUSION QUERIES": "QUERY DI OCCLUSIONE",
})

MANUAL_OVERRIDES["pt_br"].update({
    "Size:": "Tamanho:", "Opacity:": "Opacidade:", "Shown": "Visível", "Hidden": "Oculto",
    "Per-Btn": "Por Botão", "Global": "Global", "Grid:ON": "Grade: LIGADA",
    "Grid:OFF": "Grade: DESLIGADA", "Mirror": "Espelhar", "Undo": "Desfazer",
    "Reset": "Redefinir", "Defaults": "Padrões", "Cancel": "Cancelar",
    "Default": "Padrão", "Airborne": "No Ar", "Combat": "Combate", "Wall": "Parede",
    "Interaction": "Interação", "Story": "História",
})
MANUAL_OVERRIDES["es"].update({
    "Size:": "Tamaño:", "Opacity:": "Opacidad:", "Shown": "Visible", "Hidden": "Oculto",
    "Per-Btn": "Por botón", "Global": "Global", "Grid:ON": "Rejilla: SÍ",
    "Grid:OFF": "Rejilla: NO", "Mirror": "Espejo", "Undo": "Deshacer",
    "Reset": "Restablecer", "Defaults": "Predeterminados", "Cancel": "Cancelar",
    "Default": "Predeterminado", "Airborne": "En el aire", "Combat": "Combate",
    "Wall": "Pared", "Interaction": "Interacción", "Story": "Historia",
})
MANUAL_OVERRIDES["fr"].update({
    "Size:": "Taille :", "Opacity:": "Opacité :", "Shown": "Visible", "Hidden": "Masqué",
    "Per-Btn": "Par bouton", "Global": "Global", "Grid:ON": "Grille : OUI",
    "Grid:OFF": "Grille : NON", "Mirror": "Miroir", "Undo": "Défaire",
    "Reset": "Réinitialiser", "Defaults": "Par défaut", "Cancel": "Annuler",
    "Default": "Par défaut", "Airborne": "En l'air", "Combat": "Combat",
    "Wall": "Mur", "Interaction": "Interaction", "Story": "Histoire",
})
MANUAL_OVERRIDES["de"].update({
    "Size:": "Größe:", "Opacity:": "Deckkraft:", "Shown": "Sichtbar", "Hidden": "Verborgen",
    "Per-Btn": "Pro Taste", "Global": "Global", "Grid:ON": "Raster: AN",
    "Grid:OFF": "Raster: AUS", "Mirror": "Spiegeln", "Undo": "Rückgängig",
    "Reset": "Zurücksetzen", "Defaults": "Standardwerte", "Cancel": "Abbrechen",
    "Default": "Standard", "Airborne": "In der Luft", "Combat": "Kampf",
    "Wall": "Wand", "Interaction": "Interaktion", "Story": "Geschichte",
})
MANUAL_OVERRIDES["it"].update({
    "Size:": "Dimensione:", "Opacity:": "Opacità:", "Shown": "Visibile", "Hidden": "Nascosto",
    "Per-Btn": "Per tasto", "Global": "Globale", "Grid:ON": "Griglia: SÌ",
    "Grid:OFF": "Griglia: NO", "Mirror": "Specchia", "Undo": "Annulla",
    "Reset": "Reimposta", "Defaults": "Predefiniti", "Cancel": "Annulla",
    "Default": "Predefinito", "Airborne": "In aria", "Combat": "Combattimento",
    "Wall": "Parete", "Interaction": "Interazione", "Story": "Storia",
})

TOKEN_RE = re.compile(r"%[+\-# 0]*[0-9]*(?:\.[0-9*]+)?[hlLzjt]*[diuoxXfFeEgGaAcspn%]")


def mask_tokens(text):
    tokens = []

    def repl(match):
        tokens.append(match.group(0))
        return "\ue000%d\ue001" % (len(tokens) - 1)

    masked = TOKEN_RE.sub(repl, text)
    return masked, tokens


def restore_tokens(text, tokens):
    out = text
    for i, token in enumerate(tokens):
        placeholder = "\ue000%d\ue001" % i
        if placeholder not in out:
            raise ValueError("missing token placeholder %r in %r" % (placeholder, text))
        out = out.replace(placeholder, token)
    return out


def cpp_escape(text):
    out = []
    for ch in text:
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\r":
            out.append("\\r")
        elif ch == "\t":
            out.append("\\t")
        elif ord(ch) < 0x20:
            out.append("\\x%02X" % ord(ch))
        else:
            out.append(ch)
    return "".join(out)


def strip_comments(source):
    out = []
    i = 0
    n = len(source)
    while i < n:
        if source[i:i + 2] == "//":
            j = source.find("\n", i)
            i = n if j < 0 else j
        elif source[i:i + 2] == "/*":
            j = source.find("*/", i + 2)
            i = n if j < 0 else j + 2
        elif source[i] == '"':
            out.append(source[i])
            i += 1
            while i < n:
                if source[i] == "\\" and i + 1 < n:
                    out.append(source[i:i + 2])
                    i += 2
                    continue
                out.append(source[i])
                if source[i] == '"':
                    i += 1
                    break
                i += 1
        elif source[i] == "'":
            out.append(source[i])
            i += 1
            while i < n:
                if source[i] == "\\" and i + 1 < n:
                    out.append(source[i:i + 2])
                    i += 2
                    continue
                out.append(source[i])
                if source[i] == "'":
                    i += 1
                    break
                i += 1
        else:
            out.append(source[i])
            i += 1
    return "".join(out)


def decode_cxx_string(raw):
    out = []
    i = 0
    while i < len(raw):
        c = raw[i]
        if c == "\\" and i + 1 < len(raw):
            nxt = raw[i + 1]
            mapping = {"n": "\n", "r": "\r", "t": "\t", '"': '"', "'": "'", "\\": "\\"}
            out.append(mapping.get(nxt, nxt))
            i += 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def extract_strings():
    source = strip_comments(open(OVERLAY, encoding="utf-8").read())
    literals = []
    for m in re.finditer(r'"((?:[^"\\]|\\.)*)"', source):
        literals.append((m.start(), m.end(), m.group(1)))
    joined = []
    start = end = None
    current = ""
    for st, en, val in literals:
        if end is not None and source[end:st].strip() == "":
            current += val
            end = en
        else:
            if start is not None:
                joined.append(current)
            start, end, current = st, en, val
    if start is not None:
        joined.append(current)
    values = [decode_cxx_string(v) for v in joined]
    candidates = set(EXTRA_STRINGS)
    for v in values:
        if len(v) < 2 or len(v) > 512:
            continue
        if not re.search(r"[A-Za-z]{2}", v):
            continue
        if v.startswith(("#", "/", "http", "wos.", "gpu.", "eot_", "android")):
            continue
        if re.search(r"\.(png|jpg|ttf|csv|json|toml|bin|wav|ogg|mp3|zip|xex|bik|so)$", v, re.I):
            continue
        if re.match(r"^[a-z0-9_.\-]+$", v):
            continue
        if "/" in v and " " not in v:
            continue
        if re.match(r"^[\w./:+%-]+$", v) and not re.match(r"^[A-Z0-9_%+ .-]+$", v):
            continue
        if v in IDENTITY_STRINGS:
            continue
        candidates.add(v)
    return sorted(candidates)


def translate_batch(texts, target, tries=8):
    data = urllib.parse.urlencode([("q", t) for t in texts]).encode("utf-8")
    url = ("https://clients5.google.com/translate_a/t?client=dict-chrome-ex&sl=en&tl="
           + urllib.parse.quote(target))
    last_err = None
    for attempt in range(tries):
        try:
            req = urllib.request.Request(
                url, data=data,
                headers={"User-Agent": "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36"})
            with urllib.request.urlopen(req, timeout=45) as resp:
                parsed = json.loads(resp.read().decode("utf-8"))
            if isinstance(parsed, str):
                parsed = [parsed]
            if not isinstance(parsed, list) or len(parsed) != len(texts):
                raise ValueError("unexpected shape %r" % (parsed,))
            out = []
            for item in parsed:
                if isinstance(item, list):
                    item = item[0]
                if not isinstance(item, str):
                    raise ValueError("unexpected item %r" % (item,))
                out.append(item)
            return out
        except Exception as exc:  # noqa: BLE001
            last_err = exc
            time.sleep(min(30.0, 1.5 * (2 ** attempt)))
    raise RuntimeError("translation failed after %d tries: %s" % (tries, last_err))


def translate_one(text, target, cache, batch=20):
    if text in cache:
        return cache[text]
    stripped = text.strip()
    lead = text[:len(text) - len(text.lstrip())]
    trail = text[len(text.rstrip()):]
    masked, tokens = mask_tokens(stripped)
    result = translate_batch([masked], target)[0]
    restored = restore_tokens(result, tokens)
    out = lead + restored + trail
    cache[text] = out
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cache", default="/tmp/ui_lang_cache.json")
    args = ap.parse_args()

    strings = extract_strings()
    cache = {}
    if os.path.exists(args.cache):
        cache = json.load(open(args.cache, encoding="utf-8"))

    translations = {"en": {s: s for s in strings}}
    for key, target in LANGUAGES:
        table = translations.setdefault(key, {})
        manual = MANUAL_OVERRIDES.get(key, {})
        todo = []
        for s in strings:
            if s in manual:
                table[s] = manual[s]
            elif s in cache.get(target, {}):
                table[s] = cache[target][s]
            else:
                todo.append(s)
        cache.setdefault(target, {})
        for i in range(0, len(todo), 20):
            batch = todo[i:i + 20]
            masked_list = []
            token_list = []
            prefix_suffix = []
            for s in batch:
                lead = s[:len(s) - len(s.lstrip())]
                trail = s[len(s.rstrip()):]
                masked, tokens = mask_tokens(s.strip())
                prefix_suffix.append((lead, trail))
                masked_list.append(masked)
                token_list.append(tokens)
            results = translate_batch(masked_list, target)
            for s, res, tokens, (lead, trail) in zip(batch, results, token_list, prefix_suffix):
                translated = lead + restore_tokens(res, tokens) + trail
                translated = translated.replace("\u00a0", " ")
                if not translated.strip():
                    translated = s
                table[s] = translated
                cache[target][s] = translated
            print("%s %d/%d" % (key, min(i + 20, len(todo)), len(todo)), flush=True)
            json.dump(cache, open(args.cache, "w", encoding="utf-8"), ensure_ascii=False, indent=1)

    cols = ["en"] + [key for key, _ in LANGUAGES]
    lines = [
        "// Generated by tools/build_ui_lang.py. Do not edit by hand.",
        "// Machine translations of the port's native Options UI strings for the six selectable",
        "// wos.language values; English is the source key. Guest GLOBALTEXT text uses the official",
        "// game packs (and src/wos/lang_ptbr.bin for pt-BR).",
        "static constexpr UiLangEntry kUiLangEntries[] = {",
    ]
    for s in strings:
        cells = ", ".join(
            '"%s"' % cpp_escape((translations[key][s] or s).replace("\u00a0", " "))
            for key in cols)
        lines.append("    {{%s}}," % cells)
    lines.append("};")
    open(OUTPUT, "w", encoding="utf-8").write("\n".join(lines) + "\n")
    print("wrote %s (%d strings, %d languages)" % (OUTPUT, len(strings), len(cols)))


if __name__ == "__main__":
    main()
