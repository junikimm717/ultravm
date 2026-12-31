# SPDX-License-Identifier: GPL-2.0-only
"""Part of fvm-image: what can come next on the command line. The format is that of complete.h."""

import argparse


def commands_of(parser):
    """Those with a help text, and all with their parsers."""
    for action in parser._actions:
        if isinstance(action, argparse._SubParsersAction):
            return {choice.dest: choice.help for choice in action._choices_actions}, action.choices
    return {}, {}


def offer(word, description=""):
    print(f"{word}\t{description}")


def complete(parser, words, image_names):
    """The last word is the one that is being typed."""
    descriptions, parsers = commands_of(parser)
    if len(words) == 1:
        for name, description in descriptions.items():
            offer(name, description)
    if len(words) < 2 or words[0] not in parsers:
        return
    options = [action for action in parsers[words[0]]._actions if action.option_strings]
    arguments = [action for action in parsers[words[0]]._actions if not action.option_strings]
    if words[-1].startswith("-"):
        for action in options:
            offer(action.option_strings[-1], action.help)
        return
    position = sum(not word.startswith("-") for word in words[1:-1])
    kind = arguments[position].metavar if position < len(arguments) else None
    if kind in ("NAME", "IMAGE"):
        for name in image_names():
            offer(name, "image")
    elif kind == "RECIPE_DIR":
        print(":directories")
    elif kind in ("FILE", "FILE_OR_URL"):
        print(":files")
