/* desk: copied to config.h on build, edit that and rebuild */

static const char font[]       = "JetBrainsMono Nerd Font 11";
static const char label_font[] = "JetBrainsMono Nerd Font 9"; /* edit mode: names */

static const unsigned box      = 0x101010; /* the box */
static const unsigned edge     = 0x2a2a2a; /* its 1 px edge; the same as box = none */
static const unsigned ink      = 0xc8c8c8; /* text that has no colour of its own */
static const int pad           = 16;       /* from the text to the edge of the box */

static const int gap           = 40;       /* edit mode: guides this far from the screen edges */
static const int snap          = 10;       /* a guide pulls from this many pixels */
static const double dim        = 0.55;     /* how dark the desktop gets in edit mode */
static const unsigned accent   = 0x9a9a9a; /* guides, the chosen widget, hints */

/* The 16 terminal colours, made to be read on the dark box */
static const unsigned ansi[16] = {
	0x5a5a5a, 0xd08a8a, 0x97bd8f, 0xcfc48a, 0x8fa8d0, 0xb39bd0, 0x88bcc2, 0xc8c8c8,
	0x8a8a8a, 0xe0a0a0, 0xaad0a2, 0xe0d69c, 0xa3bce2, 0xc6afe2, 0x9ccfd5, 0xf0f0f0,
};
