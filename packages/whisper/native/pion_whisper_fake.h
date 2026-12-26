#define SAY_BROKEN 30001
#define SAY_FAILED 30002
#define SAY_WAIT 30003 // goes on until it is stopped
#define SAY_TEXT 30004
#define SAY_PROMPT 30005
#define SAY_BYE 30006 // the prompt as a sentence that lasts longer than the sound

int fake_models(void);
int fake_jobs(void);
int fake_threads(void);
int fake_processors(void);
long long fake_heard_samples(void);
