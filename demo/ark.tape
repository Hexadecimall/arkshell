# ark demo — record with:  vhs demo/ark.tape   (produces demo/ark.gif)
# Install VHS once:  brew install vhs   (https://github.com/charmbracelet/vhs)
#
# Tweak FontSize/Width/Height to taste; keep the GIF under ~5 MB so it embeds
# fast in the README and on social cards.

Output demo/ark.gif

Set Shell "bash"
Set FontSize 18
Set Width 1200
Set Height 720
Set Padding 22
Set Theme "Catppuccin Mocha"
Set TypingSpeed 50ms
Set PlaybackSpeed 1.0

# Launch ark (drop ARK_CHROME_TOP=off to showcase the pinned HUD bars too).
Type "ARK_CHROME_TOP=off ark"
Enter
Sleep 1200ms

# 1. Real shell: arithmetic + pipelines + fd-redirection
Type "echo $((2**10)) $((0xff)) $((5 > 3 ? 42 : 0))"
Sleep 500ms
Enter
Sleep 800ms

# 2. Native multi-shell auto-syntax (Zsh, Fish, PowerShell in one shell)
Type "z=(one two); echo ${(U)z[1]}"
Sleep 500ms
Enter
Sleep 800ms

Type "set msg hi; echo $msg (echo fish)"
Sleep 500ms
Enter
Sleep 800ms

Type "1..4 | Where-Object { $_ -gt 2 } | ForEach-Object { $_ * 10 }"
Sleep 500ms
Enter
Sleep 900ms

# 3. Autosuggestion: start typing, dim ghost text completes from history
Type "echo $((2"
Sleep 1400ms
Ctrl+U

# 4. Nushell-style bordered table
Type "ARK_NU_MODE=1 ark -c 'ls' | head -8"
Sleep 500ms
Enter
Sleep 1600ms

Type "exit"
Enter
Sleep 800ms
