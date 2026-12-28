/* The part of expat's API Pico's SSML parser uses (the guest's libexpat provides it). */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
typedef char XML_Char;
typedef struct XML_ParserStruct *XML_Parser;
enum XML_Status { XML_STATUS_ERROR = 0, XML_STATUS_OK = 1 };
enum XML_Error { XML_ERROR_NONE };
typedef void (*XML_StartElementHandler)(void *, const XML_Char *, const XML_Char **);
typedef void (*XML_EndElementHandler)(void *, const XML_Char *);
typedef void (*XML_CharacterDataHandler)(void *, const XML_Char *, int);
XML_Parser XML_ParserCreate(const XML_Char *);
void XML_ParserFree(XML_Parser);
void XML_SetUserData(XML_Parser, void *);
void XML_SetElementHandler(XML_Parser, XML_StartElementHandler, XML_EndElementHandler);
void XML_SetCharacterDataHandler(XML_Parser, XML_CharacterDataHandler);
enum XML_Status XML_Parse(XML_Parser, const char *, int, int);
enum XML_Error XML_GetErrorCode(XML_Parser);
const XML_Char *XML_ErrorString(enum XML_Error);
unsigned long XML_GetCurrentLineNumber(XML_Parser);
#ifdef __cplusplus
}
#endif
