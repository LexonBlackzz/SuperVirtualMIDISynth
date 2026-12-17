/* Open the shared engine, play a note, change a setting, read a metric and
   fetch the schema a client draws its controls from. */
#include <stdio.h>
#include <stdlib.h>
#include "frontends/SVMSAPI.h"

int main(void) {
    SVMS_Session s = 0;
    double active = 0.0;
    uint32_t bytes = 0;
    char* schema = NULL;

    if (SVMS_Open(SVMS_OPEN_SHARED, NULL, &s) != SVMS_RESULT_OK) {
        puts("no SVMS engine");
        return 1;
    }
    SVMS_SendShort(s, 0x7F3C90u); /* note on, middle C */

    if (SVMS_Set(s, "reverb.mix", "0.3") == SVMS_RESULT_RESTART_REQUIRED)
        puts("reverb.mix applies after a restart");
    if (SVMS_GetMetric(s, "voices.active", &active) == SVMS_RESULT_OK)
        printf("%.0f voices sounding\n", active);

    /* Every setting with its label, type and range, as JSON: enough to draw
       a control for a key this program was never written for. */
    if (SVMS_GetSchema(s, NULL, NULL, &bytes) == SVMS_RESULT_BUFFER_TOO_SMALL &&
        (schema = (char*)malloc(bytes)) != NULL &&
        SVMS_GetSchema(s, NULL, schema, &bytes) == SVMS_RESULT_OK)
        printf("schema: %u bytes\n", bytes);
    free(schema);

    SVMS_SendShort(s, 0x003C80u); /* note off */
    SVMS_Close(s);
    SVMSAPI_UnloadApi();
    return 0;
}
