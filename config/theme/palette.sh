# The cyberpunk palette: one source of truth for the whole desktop.
# Edit a color here, then run ./apply to regenerate every themed app (see README.md).
# Hex without '#'. Templates use @name@ (e.g. @cyan@); add alpha after it (@bg@e6).

# base
bg=06040f        # backgrounds (terminal, launcher)
surface=1a1430   # raised surfaces, terminal "black"
off=3a3456       # inactive, scrollbars
dim=6b6f9a       # secondary text, placeholders
text=d8dcff      # main text
white=ffffff

# neon
cyan=00f0ff      # primary accent: borders, cursor, focus
purple=b967ff
blue=3d7bff
yellow=fcee0a    # highlights, matches
green=05ffa1
orange=ff8c1a    # warnings (stands in for red)

# bright variants (terminal bright colors)
cyan_br=6ff7ff
purple_br=d29bff
blue_br=7aa2ff
yellow_br=fff55c
green_br=5bffc0
orange_br=ffad5c

# terminal: darker and quieter than the rest, so the neon is only where it matters
term_bg=020107   # almost black, a hint of the purple
term_text=aeb2d6 # muted text; bright white saved for bold

# fonts
font="JetBrainsMono Nerd Font"
