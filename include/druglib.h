/*
 * Drug library (dose error reduction).
 *
 * Real "smart" pumps carry a library of drugs with rate limits per drug:
 *   soft limit  the nurse must confirm the rate before the pump will run
 *   hard limit  the pump refuses to run, whatever the client asks
 *
 * The limits are enforced inside the pump driver (pumpd, /dev/pump), the only
 * process that can move the motor, so no client (dashboard, script, `echo`
 * into /dev/pump) can get around them.
 *
 * The values below are ILLUSTRATIVE ONLY, chosen for the demo. They are not
 * clinical guidance; a hospital builds its own library from its own policies.
 */
#ifndef DRUGLIB_H
#define DRUGLIB_H

typedef struct {
    const char *name;
    const char *concentration;
    int         soft_max_ml_h;
    int         hard_max_ml_h;
} drug_t;

static const drug_t DRUGS[] = {
    { "Basic infusion",     "no drug selected",  500, 999 },
    { "Normal saline 0.9%", "1000 mL bag",       500, 999 },
    { "Heparin",            "25,000 U / 250 mL",  20,  40 },
    { "Insulin (regular)",  "100 U / 100 mL",     15,  25 },
    { "Morphine",           "1 mg / mL",           5,  10 },
    { "Norepinephrine",     "4 mg / 250 mL",      30,  60 },
};

#define DRUG_COUNT ((int)(sizeof DRUGS / sizeof DRUGS[0]))

#endif
