#include "ClientChatWindow.h"
#include "../../Shared/AppIcon.h"
#include "../../Shared/Utils.h"
#include <gdiplus.h>
#include <objidl.h>
#include <commctrl.h>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <vector>
#include <string>
#include <thread>
#include <atomic>
#include <mutex>

#define WM_CHAT_CLIENT_SHOW       (WM_APP + 301)
#define WM_CHAT_CLIENT_HIDE       (WM_APP + 302)
#define WM_CHAT_CLIENT_NEW_MSG    (WM_APP + 303)
#define WM_CHAT_CLIENT_CLOSE      (WM_APP + 304)

#define IDC_CLIENT_CHAT_HISTORY   3001
#define IDC_CLIENT_CHAT_INPUT     3002
#define IDC_CLIENT_CHAT_SEND      3003

namespace {
    static const unsigned char kIconChatPng[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x30, 0x00, 0x00, 0x00, 0x30, 0x08, 0x06, 0x00, 0x00, 0x00, 0x57, 0x02, 0xF9,
        0x87, 0x00, 0x00, 0x00, 0x09, 0x70, 0x48, 0x59, 0x73, 0x00, 0x00, 0x0B, 0x13, 0x00, 0x00, 0x0B,
        0x13, 0x01, 0x00, 0x9A, 0x9C, 0x18, 0x00, 0x00, 0x04, 0xA7, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C,
        0xED, 0x98, 0x4B, 0x57, 0x5A, 0x67, 0x14, 0x86, 0x19, 0xC0, 0xE1, 0x8E, 0x02, 0x1A, 0xC6, 0x5D,
        0x4D, 0xC4, 0x18, 0x53, 0xA3, 0xFE, 0x8E, 0x4C, 0xDA, 0x44, 0x8D, 0x90, 0x34, 0x72, 0xF7, 0x16,
        0xFD, 0x07, 0x9D, 0xC4, 0x4E, 0xB2, 0xB2, 0x72, 0xAB, 0xB6, 0x49, 0xD3, 0x98, 0x9A, 0xD4, 0x2A,
        0x82, 0x5C, 0x44, 0x40, 0xBC, 0x44, 0x93, 0xD6, 0x5F, 0xD0, 0x61, 0x67, 0x49, 0xC4, 0x46, 0x91,
        0x0E, 0xCB, 0x68, 0x67, 0x7D, 0xE7, 0x3B, 0x87, 0xF3, 0x21, 0xE7, 0x70, 0xB8, 0x2A, 0x74, 0xB9,
        0xD7, 0xDA, 0x23, 0x26, 0xCF, 0xBB, 0xD7, 0xC3, 0xFB, 0xA1, 0x12, 0xC9, 0xD9, 0x9C, 0xCD, 0xD9,
        0xFC, 0x7F, 0xA6, 0x77, 0x2B, 0xFD, 0x7D, 0xEF, 0x56, 0x3A, 0xD3, 0xBB, 0xF5, 0x2F, 0xD4, 0x6A,
        0x7B, 0x36, 0xD3, 0xD0, 0xB3, 0x91, 0x86, 0xEE, 0x8D, 0xA3, 0x4C, 0xF7, 0x7A, 0x6A, 0xAA, 0xDA,
        0x01, 0x6A, 0x06, 0xDF, 0xB3, 0x49, 0xC0, 0xAF, 0x1F, 0xD1, 0x7B, 0x25, 0x91, 0xFA, 0xAF, 0xCA,
        0x01, 0x6A, 0x00, 0x4F, 0x82, 0x33, 0xF0, 0x57, 0x12, 0xCC, 0xAE, 0xA5, 0xA0, 0xAE, 0x03, 0x1C,
        0x07, 0xCF, 0xC2, 0xAF, 0xA5, 0xA0, 0x0B, 0x6D, 0xBC, 0x4E, 0x03, 0xE4, 0xEA, 0x42, 0x5E, 0x3D,
        0x85, 0xE1, 0xE3, 0x68, 0x0F, 0xE1, 0xAB, 0xD8, 0x61, 0x9D, 0x05, 0xE0, 0xD1, 0xA5, 0x3B, 0x91,
        0x7F, 0x75, 0x04, 0x4E, 0x6F, 0xB4, 0x8E, 0x02, 0xB0, 0xE0, 0xB9, 0x5F, 0xD2, 0x5C, 0x70, 0xF6,
        0xEA, 0x08, 0xFC, 0x72, 0xF4, 0x00, 0x2E, 0xAF, 0x1E, 0xD4, 0x41, 0x00, 0x41, 0x5D, 0x18, 0x78,
        0x12, 0x3C, 0xC6, 0x81, 0xA3, 0xED, 0x8C, 0x7C, 0x3A, 0xDD, 0x00, 0xA5, 0xEA, 0xC2, 0xC2, 0x77,
        0x46, 0x30, 0x7C, 0xE7, 0xCA, 0x29, 0x05, 0xE0, 0xEF, 0x74, 0x71, 0x5D, 0xD8, 0xAB, 0x23, 0xF0,
        0x4B, 0x68, 0xC3, 0xFF, 0x9C, 0x70, 0x00, 0x91, 0x4E, 0xC7, 0xE0, 0xC7, 0xAE, 0x4E, 0x82, 0x47,
        0x38, 0x70, 0xB4, 0x1D, 0xA1, 0x13, 0x0C, 0x50, 0x4C, 0xA7, 0x77, 0x89, 0xE8, 0xC2, 0xC2, 0x23,
        0x70, 0x7A, 0x83, 0xFB, 0xB5, 0x0F, 0x50, 0x4A, 0xA7, 0x8B, 0xE9, 0x92, 0x85, 0x0F, 0xEE, 0xC3,
        0x45, 0xB4, 0x81, 0x5A, 0x06, 0x28, 0xA3, 0xD3, 0x39, 0x70, 0x02, 0x9E, 0x04, 0x0F, 0x71, 0xE0,
        0x17, 0x03, 0x49, 0x68, 0x5F, 0x4E, 0x82, 0xD4, 0x13, 0x05, 0xE9, 0xE4, 0x9F, 0x20, 0x9B, 0xFC,
        0x03, 0x64, 0x13, 0xEF, 0x40, 0x36, 0xF1, 0x16, 0xA8, 0x3B, 0x3B, 0x40, 0xDD, 0xD9, 0x06, 0x6A,
        0xFC, 0x0D, 0xC8, 0xC7, 0x36, 0x41, 0x3E, 0xB6, 0x01, 0xF2, 0xD1, 0x75, 0x50, 0x8C, 0x24, 0x32,
        0xF2, 0xE1, 0xB8, 0xF0, 0x0F, 0xC0, 0x4A, 0x3B, 0x5D, 0x4C, 0x17, 0x16, 0x1E, 0x81, 0xA3, 0x35,
        0xFB, 0x93, 0x20, 0x73, 0xAF, 0x82, 0x6C, 0x92, 0x07, 0x7C, 0x7C, 0x0B, 0xC3, 0x8F, 0x6E, 0x80,
        0x62, 0x34, 0x01, 0x8A, 0x91, 0x35, 0x50, 0x8C, 0xC4, 0x41, 0xE9, 0x89, 0x09, 0xFF, 0x00, 0xAC,
        0xB4, 0xD3, 0xC5, 0x74, 0x69, 0x67, 0xAE, 0xDE, 0xEE, 0x47, 0xF0, 0x7B, 0x60, 0xF6, 0xED, 0x81,
        0xCC, 0xB5, 0xC2, 0xC0, 0x1F, 0x03, 0x1F, 0x43, 0xE0, 0xEB, 0x59, 0x78, 0xE5, 0x70, 0x0C, 0x94,
        0xC3, 0x51, 0x50, 0x7A, 0x56, 0x85, 0xB5, 0xAB, 0xB4, 0xD3, 0x2F, 0x85, 0x3F, 0x15, 0xD4, 0x05,
        0x5F, 0x1D, 0x83, 0xA3, 0x6D, 0x5B, 0xFA, 0x08, 0x94, 0x33, 0xCC, 0xAF, 0x0B, 0x79, 0x75, 0x04,
        0xEF, 0x89, 0x82, 0xCA, 0x13, 0x01, 0x95, 0x7B, 0x45, 0x38, 0x40, 0xA5, 0x9D, 0x5E, 0x48, 0x17,
        0xF2, 0xEA, 0x6D, 0x4B, 0x18, 0xFE, 0x82, 0xF7, 0x23, 0x50, 0x8E, 0xA0, 0xB0, 0x2E, 0xC4, 0xD5,
        0x55, 0x6E, 0x0C, 0xAF, 0x72, 0x85, 0x84, 0x03, 0x54, 0xDA, 0xE9, 0x24, 0x78, 0xF6, 0xEA, 0x24,
        0x38, 0x73, 0xF5, 0x36, 0x2F, 0x86, 0xBF, 0xB0, 0xF8, 0x01, 0xE4, 0xF6, 0x65, 0x4E, 0x97, 0x91,
        0x44, 0x3E, 0x38, 0x73, 0x75, 0x95, 0x2B, 0x0C, 0x6A, 0x57, 0x08, 0xD4, 0xCE, 0x60, 0x81, 0x00,
        0x6B, 0x87, 0x99, 0x4A, 0x3A, 0x1D, 0x83, 0xEF, 0x0B, 0xEA, 0xC2, 0x5E, 0x1D, 0x81, 0xA3, 0xFD,
        0x72, 0xFE, 0x3D, 0xC8, 0xED, 0x3E, 0x1E, 0x5D, 0x08, 0x70, 0x37, 0x07, 0xAE, 0x76, 0x06, 0x40,
        0xE3, 0x58, 0x16, 0x0E, 0xD0, 0x15, 0x4F, 0x4D, 0x75, 0xC5, 0x0F, 0x32, 0xE5, 0x76, 0xBA, 0x98,
        0x2E, 0x2C, 0xFC, 0xF9, 0x05, 0x0C, 0xDF, 0x7A, 0x77, 0x17, 0x14, 0xCE, 0xA0, 0x80, 0x2E, 0x61,
        0x5A, 0x17, 0xB5, 0x8B, 0x03, 0xD7, 0x38, 0xFC, 0xA0, 0xB1, 0xFB, 0x4A, 0x7F, 0x3B, 0x0A, 0x75,
        0xFA, 0x17, 0xB3, 0x7F, 0x83, 0x6C, 0x2C, 0x01, 0x52, 0x4F, 0x0C, 0x77, 0x3A, 0xAA, 0x45, 0x77,
        0x84, 0x6E, 0x17, 0xFA, 0x0B, 0xEA, 0x0C, 0x61, 0xCF, 0x1D, 0x01, 0xAC, 0x8B, 0xDD, 0x0F, 0x0A,
        0x9B, 0x0F, 0x14, 0xB6, 0x25, 0x1A, 0x9E, 0x86, 0x16, 0xD4, 0x25, 0x00, 0x6A, 0x27, 0x03, 0xEE,
        0xF0, 0x81, 0xC6, 0xBE, 0x04, 0x5A, 0x9B, 0xB7, 0xF4, 0x00, 0xC2, 0x5F, 0xD2, 0xE4, 0x2E, 0x35,
        0x9E, 0x00, 0xE9, 0xC4, 0x3B, 0x81, 0xC7, 0xE8, 0x0D, 0x50, 0x44, 0x2D, 0x92, 0xED, 0xA2, 0x1C,
        0x2E, 0x4E, 0x17, 0x0D, 0x0B, 0x6E, 0xF7, 0x82, 0xD6, 0xB6, 0x08, 0xDA, 0xA1, 0x85, 0x32, 0x02,
        0xF0, 0xE8, 0x62, 0x0E, 0xEC, 0xED, 0x9E, 0x8F, 0x1E, 0xEA, 0xA4, 0xE8, 0x11, 0x12, 0x7A, 0x45,
        0x69, 0x78, 0xE1, 0x5A, 0x54, 0x16, 0xA1, 0x8B, 0x96, 0xBE, 0xFA, 0x22, 0x68, 0x6D, 0x0B, 0xA0,
        0x1B, 0xFA, 0x1D, 0x74, 0xB7, 0xE7, 0x4B, 0x0F, 0x70, 0xBC, 0xD3, 0xCD, 0x7E, 0x0C, 0x8F, 0x3E,
        0xC3, 0xF0, 0x02, 0xAF, 0x68, 0xB6, 0x5D, 0x78, 0x6A, 0xB1, 0x90, 0x2E, 0x76, 0x4E, 0x17, 0xF6,
        0xEA, 0xBA, 0xA1, 0x79, 0xD0, 0xDD, 0xFE, 0x0D, 0x9A, 0xBE, 0x7D, 0x5D, 0x7A, 0x00, 0xF2, 0x4B,
        0x4A, 0xC3, 0xBF, 0xC2, 0xF0, 0x74, 0x00, 0x16, 0x7E, 0x3C, 0x57, 0x97, 0xDC, 0x57, 0x34, 0x9E,
        0x0F, 0x5E, 0xA4, 0x2E, 0x3A, 0xE6, 0xEA, 0x18, 0xFE, 0x15, 0x34, 0xDD, 0x9A, 0x2B, 0x23, 0x00,
        0xD3, 0xE9, 0x66, 0x5F, 0x2E, 0x3C, 0x1A, 0xEE, 0x15, 0x2D, 0x46, 0x17, 0x02, 0xBC, 0x48, 0x5D,
        0x74, 0xCC, 0xD5, 0x59, 0xF8, 0xE6, 0x5B, 0x2F, 0x4B, 0x0F, 0x60, 0xF6, 0x27, 0xD3, 0x6D, 0x3C,
        0xF0, 0x68, 0x8A, 0xD2, 0x25, 0xFB, 0x8A, 0x86, 0xB3, 0xE0, 0x42, 0xBA, 0xE8, 0x10, 0xF8, 0x10,
        0x1F, 0xF8, 0xAF, 0xD0, 0x7C, 0xF3, 0x25, 0x34, 0xDF, 0x9C, 0x2D, 0xA3, 0x46, 0x43, 0xFB, 0xA6,
        0x0E, 0xEF, 0x5F, 0x14, 0xDF, 0x67, 0xE5, 0xE9, 0x92, 0x5B, 0x8B, 0xDA, 0x3C, 0x5D, 0x38, 0xF0,
        0x26, 0x02, 0x5C, 0x6F, 0x7D, 0x01, 0x7A, 0xEB, 0x2F, 0xD5, 0xFD, 0x1B, 0xA2, 0x7C, 0x5D, 0xBC,
        0x22, 0xBA, 0x70, 0xE0, 0xCD, 0x0C, 0xB8, 0xDE, 0xF2, 0x1C, 0xF4, 0x96, 0x9F, 0xAB, 0x1C, 0xA0,
        0xA6, 0xBA, 0xBC, 0xC8, 0x01, 0x37, 0x0C, 0x3E, 0x03, 0xC3, 0xE0, 0xD3, 0xEA, 0x06, 0x28, 0xF4,
        0xA3, 0x8B, 0xEF, 0x15, 0x2D, 0x55, 0x17, 0x3D, 0x01, 0x6E, 0xB8, 0xF1, 0x13, 0x18, 0x6F, 0xFC,
        0x58, 0xDD, 0x00, 0x2A, 0x4F, 0x24, 0x53, 0x58, 0x97, 0x42, 0xB5, 0xF8, 0x5A, 0x54, 0x17, 0x1A,
        0x9E, 0x01, 0x37, 0x0E, 0xCC, 0x80, 0x61, 0x60, 0xBA, 0xBA, 0xFF, 0x92, 0x57, 0xBA, 0xC3, 0x53,
        0x2A, 0x57, 0x28, 0xC3, 0xA7, 0x0B, 0xAE, 0x45, 0x04, 0xBF, 0x20, 0xAE, 0x8B, 0x95, 0x5F, 0x17,
        0x1A, 0x7E, 0x00, 0xC1, 0x4F, 0x83, 0xB1, 0xFF, 0x87, 0x8C, 0xB1, 0xEF, 0xF1, 0x5D, 0x49, 0x3D,
        0x8C, 0xC9, 0x3A, 0xA7, 0x6E, 0xB2, 0xCE, 0x6E, 0x67, 0x75, 0xB1, 0xE4, 0xEB, 0x22, 0xA9, 0xF7,
        0x31, 0x59, 0xE7, 0xD4, 0x7A, 0xCB, 0xF3, 0x6D, 0xEE, 0xEA, 0x4F, 0x73, 0x74, 0x91, 0x34, 0xC2,
        0x98, 0xAC, 0x73, 0x6A, 0xC3, 0xE0, 0xB3, 0x6D, 0x4E, 0x97, 0x19, 0x56, 0x97, 0xC6, 0x08, 0x90,
        0x0D, 0x31, 0x30, 0xB3, 0x43, 0xC3, 0xF7, 0x4F, 0x43, 0x4B, 0xFF, 0x13, 0x68, 0xE9, 0x7B, 0xDC,
        0x38, 0x01, 0xD0, 0x98, 0xAC, 0xF7, 0xD4, 0xC6, 0xFE, 0x27, 0x3B, 0x2D, 0x7D, 0x18, 0xBE, 0xF5,
        0xFA, 0xC3, 0xC6, 0x0A, 0xC0, 0x86, 0x68, 0xBD, 0xF6, 0x68, 0x07, 0xC1, 0xB7, 0x5E, 0x7B, 0xD0,
        0x78, 0x01, 0xD0, 0x18, 0x2C, 0x8F, 0x74, 0x2D, 0xDF, 0xDC, 0xDF, 0x3D, 0xF7, 0xF5, 0xFD, 0x23,
        0x49, 0xA3, 0x4E, 0xC7, 0xF5, 0xEF, 0xA8, 0x73, 0x57, 0x1F, 0x9A, 0x4E, 0x9B, 0xE3, 0x44, 0xE6,
        0x33, 0x52, 0x3C, 0x67, 0xD8, 0x8D, 0x6B, 0xC8, 0xE8, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E,
        0x44, 0xAE, 0x42, 0x60, 0x82,
    };

    static const unsigned char kIconSendWhitePng[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x30, 0x00, 0x00, 0x00, 0x30, 0x08, 0x06, 0x00, 0x00, 0x00, 0x57, 0x02, 0xF9,
        0x87, 0x00, 0x00, 0x00, 0x09, 0x70, 0x48, 0x59, 0x73, 0x00, 0x00, 0x0B, 0x13, 0x00, 0x00, 0x0B,
        0x13, 0x01, 0x00, 0x9A, 0x9C, 0x18, 0x00, 0x00, 0x01, 0x31, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C,
        0xED, 0xD9, 0x2B, 0x4E, 0xC5, 0x50, 0x10, 0x06, 0xE0, 0x2A, 0x14, 0x96, 0xA0, 0x10, 0x78, 0x12,
        0x04, 0x02, 0x04, 0x02, 0x83, 0xC3, 0xC2, 0x12, 0x08, 0x0E, 0x87, 0x40, 0xB2, 0x01, 0x1C, 0x09,
        0xEA, 0xAE, 0x00, 0x42, 0x82, 0x41, 0xE3, 0xEE, 0x06, 0xBA, 0x08, 0x1E, 0x09, 0x04, 0x01, 0x41,
        0xF4, 0xC3, 0x94, 0x50, 0x12, 0xDE, 0xBD, 0xA7, 0xED, 0x94, 0xFE, 0x2B, 0x98, 0x2F, 0x7D, 0x9C,
        0x99, 0x39, 0x59, 0x36, 0x64, 0xC8, 0x90, 0x77, 0xC1, 0x01, 0xEE, 0x70, 0x82, 0xC5, 0x2C, 0x5A,
        0x70, 0xEF, 0x2D, 0x05, 0x4E, 0x43, 0x41, 0x70, 0x51, 0x01, 0xC4, 0x83, 0x60, 0xF3, 0x03, 0x40,
        0x15, 0x72, 0x8E, 0xA5, 0xAC, 0xAB, 0xC1, 0x14, 0xAE, 0xBE, 0x40, 0x74, 0x1F, 0x82, 0xC3, 0x6F,
        0x00, 0xDD, 0x86, 0x60, 0xE1, 0x87, 0x80, 0xEE, 0x42, 0x30, 0xFE, 0x25, 0xA2, 0x5B, 0x10, 0x6C,
        0xFF, 0x01, 0xD0, 0x1D, 0x08, 0xA6, 0xF1, 0x50, 0x03, 0xD1, 0x3E, 0x04, 0xA3, 0x9A, 0x80, 0x76,
        0x21, 0x58, 0x9D, 0x10, 0xA0, 0x3D, 0x08, 0xF2, 0x09, 0x23, 0x9A, 0x85, 0x60, 0x2F, 0x01, 0xA0,
        0x39, 0x08, 0x66, 0xF1, 0x9C, 0x10, 0x91, 0x1E, 0x82, 0x33, 0xCD, 0xA4, 0x48, 0x02, 0xC1, 0x32,
        0x1E, 0x1B, 0x42, 0xA4, 0xE9, 0x7E, 0x31, 0x83, 0x8D, 0xF2, 0x9B, 0x18, 0x95, 0x27, 0x75, 0x75,
        0x76, 0x48, 0x91, 0x22, 0x79, 0x1B, 0x8F, 0x39, 0xAC, 0x63, 0x17, 0xC7, 0xB8, 0xC4, 0x4D, 0x22,
        0xC8, 0x7C, 0x32, 0xC8, 0x27, 0x4F, 0x6C, 0x0D, 0x3B, 0x38, 0x2A, 0x8B, 0xA8, 0x9B, 0x7C, 0x00,
        0x84, 0x7D, 0x85, 0x44, 0xFE, 0x88, 0xB1, 0x82, 0xA7, 0xC4, 0xC5, 0xA6, 0xFB, 0xFB, 0x84, 0x3E,
        0xC8, 0x44, 0x6F, 0x25, 0xF4, 0xA0, 0x99, 0xCB, 0x43, 0x16, 0xDE, 0x8B, 0x81, 0x46, 0xE4, 0x91,
        0x52, 0xF4, 0xA1, 0x5E, 0x0F, 0xD6, 0x2A, 0xE3, 0x90, 0x85, 0xF7, 0x62, 0xB5, 0x28, 0xF2, 0x72,
        0x57, 0xF4, 0xF5, 0x3A, 0xB6, 0x42, 0x16, 0xDE, 0xA7, 0x2B, 0xA6, 0xDB, 0x90, 0x85, 0xBF, 0x06,
        0xFB, 0xB8, 0x0E, 0x7B, 0xCD, 0x3A, 0x64, 0xC8, 0x3F, 0xCB, 0x0B, 0xDF, 0x91, 0xB6, 0x36, 0x99,
        0x94, 0x2B, 0x8E, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
    };

    HWND g_hClientChatWnd = NULL;
    HWND g_hHistoryEdit = NULL;
    HWND g_hInputEdit = NULL;
    HWND g_hBtnSend = NULL;
    WNDPROC g_oldEditProc = NULL;
    HWND g_hHoveredBtn = NULL;
    bool g_inputHasFocus = false;
    HFONT g_hFontNormal = NULL;
    HFONT g_hFontBold = NULL;
    HBRUSH g_hBgBrush = NULL;
    HBRUSH g_hWhiteBrush = NULL;
    Gdiplus::Bitmap* g_bmpChat = nullptr;
    Gdiplus::Bitmap* g_bmpSend = nullptr;

    TcpServer* g_controlServer = nullptr;
    std::mutex g_cs;

    std::vector<std::wstring> g_pendingMessages;
    std::thread g_uiThread;
    DWORD g_uiThreadId = 0;
    std::atomic<bool> g_isThreadRunning(false);
    std::atomic<bool> g_isWindowReady(false);

    Gdiplus::Bitmap* DecodePngToBitmap(const unsigned char* data, size_t size) {
        if (!data || size == 0) return nullptr;
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, size);
        if (!hMem) return nullptr;
        void* pMem = GlobalLock(hMem);
        if (!pMem) {
            GlobalFree(hMem);
            return nullptr;
        }
        std::memcpy(pMem, data, size);
        GlobalUnlock(hMem);

        IStream* pStream = nullptr;
        if (FAILED(CreateStreamOnHGlobal(hMem, TRUE, &pStream)) || !pStream) {
            GlobalFree(hMem);
            return nullptr;
        }

        Gdiplus::Bitmap* srcBmp = Gdiplus::Bitmap::FromStream(pStream);
        Gdiplus::Bitmap* outBmp = nullptr;
        if (srcBmp && srcBmp->GetLastStatus() == Gdiplus::Ok) {
            UINT w = srcBmp->GetWidth();
            UINT h = srcBmp->GetHeight();
            if (w > 0 && h > 0) {
                Gdiplus::Bitmap* copyBmp = new Gdiplus::Bitmap((INT)w, (INT)h, PixelFormat32bppPARGB);
                if (copyBmp && copyBmp->GetLastStatus() == Gdiplus::Ok) {
                    Gdiplus::Graphics g(copyBmp);
                    g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
                    g.DrawImage(srcBmp, 0, 0, (INT)w, (INT)h);
                    outBmp = copyBmp;
                } else {
                    delete copyBmp;
                }
            }
        }
        delete srcBmp;
        pStream->Release();
        return outBmp;
    }

    void DrawBitmapScaled(Gdiplus::Graphics& g, Gdiplus::Bitmap* bmp, float x, float y, float w, float h) {
        if (!bmp) return;
        Gdiplus::InterpolationMode prevInterp = g.GetInterpolationMode();
        Gdiplus::PixelOffsetMode prevOffset = g.GetPixelOffsetMode();
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.DrawImage(bmp, Gdiplus::RectF(x, y, w, h));
        g.SetInterpolationMode(prevInterp);
        g.SetPixelOffsetMode(prevOffset);
    }

    float GetDpiScale(HWND hwnd) {
        typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);
        static PFN_GetDpiForWindow pGetDpiForWindow = (PFN_GetDpiForWindow)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
        UINT dpi = 96;
        if (pGetDpiForWindow && hwnd) {
            dpi = pGetDpiForWindow(hwnd);
        } else {
            HDC hdc = GetDC(hwnd);
            if (hdc) {
                dpi = GetDeviceCaps(hdc, LOGPIXELSY);
                ReleaseDC(hwnd, hdc);
            }
        }
        if (dpi == 0) dpi = 96;
        return (float)dpi / 96.0f;
    }

    void AddRoundRectPath(Gdiplus::GraphicsPath& path, const Gdiplus::RectF& rect, float radius) {
        float d = radius * 2.0f;
        if (d > rect.Width) d = rect.Width;
        if (d > rect.Height) d = rect.Height;
        path.Reset();
        path.AddArc(rect.X, rect.Y, d, d, 180.0f, 90.0f);
        path.AddArc(rect.X + rect.Width - d, rect.Y, d, d, 270.0f, 90.0f);
        path.AddArc(rect.X + rect.Width - d, rect.Y + rect.Height - d, d, d, 0.0f, 90.0f);
        path.AddArc(rect.X, rect.Y + rect.Height - d, d, d, 90.0f, 90.0f);
        path.CloseFigure();
    }

    std::wstring GetCurrentTimeString() {
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t buf[16];
        swprintf_s(buf, L"[%02d:%02d]", st.wHour, st.wMinute);
        return buf;
    }

    void AppendMessageToHistory(const std::wstring& line) {
        if (!g_hHistoryEdit || !IsWindow(g_hHistoryEdit)) return;
        int len = GetWindowTextLengthW(g_hHistoryEdit);
        SendMessageW(g_hHistoryEdit, EM_SETSEL, len, len);
        SendMessageW(g_hHistoryEdit, EM_REPLACESEL, FALSE, (LPARAM)(line + L"\r\n").c_str());
        SendMessageW(g_hHistoryEdit, EM_SCROLLCARET, 0, 0);
    }

    LRESULT HandleEditPlaceholder(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, WNDPROC oldProc, HFONT font, const wchar_t* placeholder) {
        if (uMsg == WM_PAINT) {
            LRESULT res = CallWindowProcW(oldProc, hWnd, uMsg, wParam, lParam);
            if (GetWindowTextLengthW(hWnd) == 0 && placeholder && placeholder[0] != L'\0') {
                HDC hdc = GetDC(hWnd);
                if (hdc) {
                    RECT rc;
                    GetClientRect(hWnd, &rc);
                    RECT fmtRc = {};
                    SendMessageW(hWnd, EM_GETRECT, 0, (LPARAM)&fmtRc);
                    LONG leftMargin = (LONG)LOWORD(SendMessageW(hWnd, EM_GETMARGINS, 0, 0));
                    LONG baseLeft = rc.left;
                    if (fmtRc.left > baseLeft) baseLeft = fmtRc.left;
                    if (leftMargin > baseLeft) baseLeft = leftMargin;
                    int dpi = GetDeviceCaps(hdc, LOGPIXELSY);
                    if (dpi <= 0) dpi = 96;
                    float scale = (float)dpi / 96.0f;
                    LONG caretGap = (LONG)std::round(5.0f * scale);
                    bool focused = (GetFocus() == hWnd);
                    rc.left = baseLeft + caretGap;
                    if (focused) {
                        POINT caretPt = {};
                        LONG maxCaretX = baseLeft + (LONG)std::round(8.0f * scale);
                        if (GetCaretPos(&caretPt) && caretPt.x >= 0 && caretPt.x <= maxCaretX) {
                            LONG minAfterCaret = caretPt.x + caretGap;
                            if (minAfterCaret > rc.left) rc.left = minAfterCaret;
                        }
                        HideCaret(hWnd);
                    }
                    HGDIOBJ oldF = font ? SelectObject(hdc, font) : NULL;
                    SetBkMode(hdc, TRANSPARENT);
                    SetTextColor(hdc, RGB(148, 163, 184));
                    DrawTextW(hdc, placeholder, -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    if (oldF) SelectObject(hdc, oldF);
                    if (focused) ShowCaret(hWnd);
                    ReleaseDC(hWnd, hdc);
                }
            }
            return res;
        }
        if (uMsg == WM_CHAR || uMsg == WM_PASTE || uMsg == WM_CUT || uMsg == WM_CLEAR || uMsg == WM_SETTEXT) {
            int beforeLen = GetWindowTextLengthW(hWnd);
            LRESULT res = CallWindowProcW(oldProc, hWnd, uMsg, wParam, lParam);
            int afterLen = GetWindowTextLengthW(hWnd);
            if (beforeLen == 0 || afterLen == 0) {
                InvalidateRect(hWnd, NULL, TRUE);
            }
            return res;
        }
        if (uMsg == WM_SETFOCUS || uMsg == WM_KILLFOCUS) {
            LRESULT res = CallWindowProcW(oldProc, hWnd, uMsg, wParam, lParam);
            if (GetWindowTextLengthW(hWnd) == 0) {
                InvalidateRect(hWnd, NULL, TRUE);
            }
            return res;
        }
        return CallWindowProcW(oldProc, hWnd, uMsg, wParam, lParam);
    }

    LRESULT CALLBACK ClientInputEditSubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
        if ((uMsg == WM_KEYDOWN || uMsg == WM_CHAR) && wParam == VK_RETURN) {
            if (uMsg == WM_KEYDOWN) {
                SendMessageW(GetParent(hWnd), WM_COMMAND, MAKEWPARAM(IDC_CLIENT_CHAT_SEND, BN_CLICKED), (LPARAM)hWnd);
            }
            return 0;
        } else if (uMsg == WM_SETFOCUS) {
            g_inputHasFocus = true;
            InvalidateRect(GetParent(hWnd), NULL, FALSE);
        } else if (uMsg == WM_KILLFOCUS) {
            g_inputHasFocus = false;
            InvalidateRect(GetParent(hWnd), NULL, FALSE);
        }
        return HandleEditPlaceholder(hWnd, uMsg, wParam, lParam, g_oldEditProc, g_hFontNormal, L"Gửi tin nhắn ở đây");
    }

    void SendCurrentMessage() {
        if (!g_hInputEdit || !g_controlServer) return;

        wchar_t buf[1024] = {0};
        GetWindowTextW(g_hInputEdit, buf, 1024);
        std::wstring wmsg = buf;

        while (!wmsg.empty() && (wmsg.back() == L' ' || wmsg.back() == L'\r' || wmsg.back() == L'\n' || wmsg.back() == L'\t')) {
            wmsg.pop_back();
        }
        size_t first = wmsg.find_first_not_of(L" \t\r\n");
        if (first == std::wstring::npos) return;
        wmsg = wmsg.substr(first);

        std::string utf8Msg = Utils::WideToUtf8(wmsg);
        if (utf8Msg.empty()) return;

        Protocol::ChatMessagePayload payload = {0};
        strncpy_s(payload.sender, "Máy khách", sizeof(payload.sender) - 1);
        strncpy_s(payload.message, utf8Msg.c_str(), sizeof(payload.message) - 1);
        payload.timestamp = GetTickCount64();

        if (g_controlServer->SendPacket(Protocol::MSG_CHAT_MESSAGE, (const char*)&payload, sizeof(payload))) {
            std::wstring timeStr = GetCurrentTimeString();
            AppendMessageToHistory(timeStr + L" Bạn: " + wmsg);
            SetWindowTextW(g_hInputEdit, L"");
            SetFocus(g_hInputEdit);
        }
    }

    LRESULT CALLBACK ClientChatWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        float scale = GetDpiScale(hwnd);
        int headerH = (int)std::round(56.0f * scale);
        int inputH = (int)std::round(36.0f * scale);
        int pad = (int)std::round(14.0f * scale);
        int gap = (int)std::round(10.0f * scale);
        int btnW = (int)std::round(88.0f * scale);

        switch (msg) {
            case WM_CREATE: {
                g_hBgBrush = CreateSolidBrush(RGB(241, 245, 249));
                g_hWhiteBrush = CreateSolidBrush(RGB(255, 255, 255));
                if (!g_bmpChat) g_bmpChat = DecodePngToBitmap(kIconChatPng, sizeof(kIconChatPng));
                if (!g_bmpSend) g_bmpSend = DecodePngToBitmap(kIconSendWhitePng, sizeof(kIconSendWhitePng));

                g_hHistoryEdit = CreateWindowExW(0, L"EDIT", L"",
                    WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_CLIENT_CHAT_HISTORY, GetModuleHandle(NULL), NULL);

                g_hInputEdit = CreateWindowExW(0, L"EDIT", L"",
                    WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_CLIENT_CHAT_INPUT, GetModuleHandle(NULL), NULL);
                SendMessageW(g_hInputEdit, EM_SETCUEBANNER, TRUE, (LPARAM)L"Gửi tin nhắn ở đây");
                g_oldEditProc = (WNDPROC)SetWindowLongPtrW(g_hInputEdit, GWLP_WNDPROC, (LONG_PTR)ClientInputEditSubclassProc);

                g_hBtnSend = CreateWindowExW(0, L"BUTTON", L"Gửi",
                    WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_CLIENT_CHAT_SEND, GetModuleHandle(NULL), NULL);

                g_hFontNormal = CreateFontW((int)(-13.5f * scale), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
                g_hFontBold = CreateFontW((int)(-13.0f * scale), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
                SendMessageW(g_hHistoryEdit, WM_SETFONT, (WPARAM)g_hFontNormal, TRUE);
                SendMessageW(g_hInputEdit, WM_SETFONT, (WPARAM)g_hFontNormal, TRUE);

                {
                    std::lock_guard<std::mutex> lock(g_cs);
                    for (const auto& line : g_pendingMessages) {
                        AppendMessageToHistory(line);
                    }
                    g_pendingMessages.clear();
                }

                SetFocus(g_hInputEdit);
                return 0;
            }

            case WM_GETMINMAXINFO: {
                MINMAXINFO* pMMI = (MINMAXINFO*)lp;
                pMMI->ptMinTrackSize.x = (LONG)std::round(340.0f * scale);
                pMMI->ptMinTrackSize.y = (LONG)std::round(380.0f * scale);
                return 0;
            }

            case WM_SIZE: {
                int w = LOWORD(lp);
                int h = HIWORD(lp);
                int innerPad = (int)std::round(8.0f * scale);

                int historyBoxY = headerH + pad;
                int historyBoxH = h - historyBoxY - inputH - pad * 2;
                if (historyBoxH < 60) historyBoxH = 60;

                MoveWindow(g_hHistoryEdit,
                    pad + innerPad,
                    historyBoxY + innerPad,
                    w - pad * 2 - innerPad * 2,
                    historyBoxH - innerPad * 2,
                    TRUE);

                int inputY = h - inputH - pad;
                int inputBoxW = w - pad * 2 - gap - btnW;
                if (inputBoxW < 100) inputBoxW = 100;

                int editH = (int)std::round(20.0f * scale);
                int editY = inputY + (inputH - editH) / 2;
                MoveWindow(g_hInputEdit,
                    pad + (int)std::round(10.0f * scale),
                    editY,
                    inputBoxW - (int)std::round(20.0f * scale),
                    editH,
                    TRUE);
                MoveWindow(g_hBtnSend, pad + inputBoxW + gap, inputY, btnW, inputH, TRUE);

                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            case WM_ERASEBKGND:
                return 1;

            case WM_CTLCOLOREDIT:
            case WM_CTLCOLORSTATIC: {
                HDC hdcCtl = (HDC)wp;
                HWND hCtl = (HWND)lp;
                if (hCtl == g_hHistoryEdit || hCtl == g_hInputEdit) {
                    SetTextColor(hdcCtl, RGB(15, 23, 42));
                    SetBkColor(hdcCtl, RGB(255, 255, 255));
                    return (LRESULT)g_hWhiteBrush;
                }
                break;
            }

            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT rc;
                GetClientRect(hwnd, &rc);
                int w = rc.right;
                int h = rc.bottom;
                if (w <= 0 || h <= 0) {
                    EndPaint(hwnd, &ps);
                    return 0;
                }

                HDC memDC = CreateCompatibleDC(hdc);
                HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
                HGDIOBJ oldBmp = SelectObject(memDC, memBmp);

                {
                    Gdiplus::Graphics g(memDC);
                    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                    Gdiplus::SolidBrush bodyBg(Gdiplus::Color(255, 241, 245, 249));
                    g.FillRectangle(&bodyBg, 0, 0, w, h);

                    Gdiplus::SolidBrush headerBg(Gdiplus::Color(255, 30, 41, 59));
                    g.FillRectangle(&headerBg, 0, 0, w, headerH);
                    Gdiplus::Pen headerLine(Gdiplus::Color(255, 51, 65, 85), 1.0f);
                    g.DrawLine(&headerLine, 0.0f, (float)headerH - 1.0f, (float)w, (float)headerH - 1.0f);

                    float iconSz = 26.0f * scale;
                    float iconX = 14.0f * scale;
                    float iconY = ((float)headerH - iconSz) / 2.0f;
                    DrawBitmapScaled(g, g_bmpChat, iconX, iconY, iconSz, iconSz);

                    Gdiplus::FontFamily ff(L"Segoe UI");
                    Gdiplus::Font fontTitle(&ff, 13.0f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                    Gdiplus::Font fontSub(&ff, 10.5f * scale, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

                    Gdiplus::SolidBrush titleBrush(Gdiplus::Color(255, 255, 255, 255));
                    Gdiplus::SolidBrush subBrush(Gdiplus::Color(255, 148, 163, 184));

                    float textX = iconX + iconSz + 10.0f * scale;
                    g.DrawString(L"Trò chuyện với Quản lý", -1, &fontTitle, Gdiplus::PointF(textX, 10.0f * scale), &titleBrush);
                    g.DrawString(L"Kết nối trực tiếp hai chiều với quản lý qua LAN", -1, &fontSub, Gdiplus::PointF(textX, 30.0f * scale), &subBrush);

                    Gdiplus::SolidBrush whiteBrush(Gdiplus::Color(255, 255, 255, 255));
                    Gdiplus::Pen cardBorder(Gdiplus::Color(255, 203, 213, 225), 1.0f);

                    int historyBoxY = headerH + pad;
                    int historyBoxH = h - historyBoxY - inputH - pad * 2;
                    if (historyBoxH < 60) historyBoxH = 60;
                    Gdiplus::RectF histRect((float)pad, (float)historyBoxY, (float)(w - pad * 2), (float)historyBoxH);
                    Gdiplus::GraphicsPath histPath;
                    AddRoundRectPath(histPath, histRect, 8.0f * scale);
                    g.FillPath(&whiteBrush, &histPath);
                    g.DrawPath(&cardBorder, &histPath);

                    int inputY = h - inputH - pad;
                    int inputBoxW = w - pad * 2 - gap - btnW;
                    if (inputBoxW < 100) inputBoxW = 100;
                    Gdiplus::RectF inputRect((float)pad, (float)inputY, (float)inputBoxW, (float)inputH);
                    Gdiplus::GraphicsPath inputPath;
                    AddRoundRectPath(inputPath, inputRect, 7.0f * scale);
                    Gdiplus::Pen inputBorder(g_inputHasFocus ? Gdiplus::Color(255, 37, 99, 235) : Gdiplus::Color(255, 203, 213, 225),
                                             g_inputHasFocus ? 1.6f : 1.0f);
                    g.FillPath(&whiteBrush, &inputPath);
                    g.DrawPath(&inputBorder, &inputPath);
                }

                BitBlt(hdc, 0, 0, w, h, memDC, 0, 0, SRCCOPY);
                SelectObject(memDC, oldBmp);
                DeleteObject(memBmp);
                DeleteDC(memDC);

                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_LBUTTONDOWN: {
                int x = LOWORD(lp);
                int y = HIWORD(lp);
                RECT rc;
                GetClientRect(hwnd, &rc);
                int inputY = rc.bottom - inputH - pad;
                int inputBoxW = rc.right - pad * 2 - gap - btnW;
                if (x >= pad && x <= pad + inputBoxW && y >= inputY && y <= inputY + inputH) {
                    SetFocus(g_hInputEdit);
                }
                break;
            }

            case WM_SETCURSOR: {
                HWND hHit = (HWND)wp;
                if (hHit == g_hBtnSend) {
                    if (g_hHoveredBtn != g_hBtnSend) {
                        g_hHoveredBtn = g_hBtnSend;
                        InvalidateRect(g_hBtnSend, NULL, FALSE);
                    }
                    TRACKMOUSEEVENT tme = { sizeof(TRACKMOUSEEVENT), TME_LEAVE, hwnd, 0 };
                    TrackMouseEvent(&tme);
                    SetCursor(LoadCursorW(NULL, IDC_HAND));
                    return TRUE;
                } else if (g_hHoveredBtn == g_hBtnSend) {
                    g_hHoveredBtn = NULL;
                    InvalidateRect(g_hBtnSend, NULL, FALSE);
                }
                break;
            }

            case WM_MOUSELEAVE: {
                if (g_hHoveredBtn) {
                    HWND old = g_hHoveredBtn;
                    g_hHoveredBtn = NULL;
                    InvalidateRect(old, NULL, FALSE);
                }
                return 0;
            }

            case WM_DRAWITEM: {
                LPDRAWITEMSTRUCT pDIS = (LPDRAWITEMSTRUCT)lp;
                if (!pDIS || pDIS->CtlID != IDC_CLIENT_CHAT_SEND) break;

                bool isHover = (pDIS->hwndItem == g_hHoveredBtn);
                bool isPressed = (pDIS->itemState & ODS_SELECTED) != 0;
                Gdiplus::Graphics g(pDIS->hDC);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                Gdiplus::RectF outer((float)pDIS->rcItem.left, (float)pDIS->rcItem.top,
                                     (float)(pDIS->rcItem.right - pDIS->rcItem.left),
                                     (float)(pDIS->rcItem.bottom - pDIS->rcItem.top));
                Gdiplus::SolidBrush bgClear(Gdiplus::Color(255, 241, 245, 249));
                g.FillRectangle(&bgClear, outer);

                Gdiplus::RectF r(outer.X + 0.5f, outer.Y + 0.5f, outer.Width - 1.5f, outer.Height - 1.5f);
                Gdiplus::GraphicsPath path;
                AddRoundRectPath(path, r, 7.0f * scale);

                Gdiplus::Color fill = isPressed ? Gdiplus::Color(255, 30, 58, 138) :
                                      (isHover  ? Gdiplus::Color(255, 29, 78, 216) :
                                                  Gdiplus::Color(255, 37, 99, 235));
                Gdiplus::SolidBrush fillBrush(fill);
                g.FillPath(&fillBrush, &path);

                Gdiplus::FontFamily ff(L"Segoe UI");
                Gdiplus::Font font(&ff, 12.5f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 255, 255, 255));

                float iconSize = 15.0f * scale;
                float iconGap = 6.0f * scale;
                Gdiplus::StringFormat sfMeasure(Gdiplus::StringFormat::GenericTypographic());
                sfMeasure.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
                Gdiplus::RectF textBounds;
                g.MeasureString(L"Gửi", -1, &font, Gdiplus::PointF(0.0f, 0.0f), &sfMeasure, &textBounds);

                float totalW = iconSize + iconGap + textBounds.Width;
                float startX = r.X + (r.Width - totalW) / 2.0f;
                if (startX < r.X + 6.0f) startX = r.X + 6.0f;
                DrawBitmapScaled(g, g_bmpSend, startX, r.Y + (r.Height - iconSize) / 2.0f, iconSize, iconSize);

                Gdiplus::StringFormat sfDraw(Gdiplus::StringFormat::GenericTypographic());
                sfDraw.SetAlignment(Gdiplus::StringAlignmentNear);
                sfDraw.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                sfDraw.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
                float textX = startX + iconSize + iconGap;
                float availW = r.GetRight() - textX - 4.0f;
                if (availW < 1.0f) availW = 1.0f;
                g.DrawString(L"Gửi", -1, &font, Gdiplus::RectF(textX, r.Y, availW, r.Height), &sfDraw, &textBrush);
                return TRUE;
            }

            case WM_COMMAND: {
                int id = LOWORD(wp);
                int code = HIWORD(wp);
                if (id == IDC_CLIENT_CHAT_SEND && code == BN_CLICKED) {
                    SendCurrentMessage();
                    return 0;
                }
                break;
            }

            case WM_CHAT_CLIENT_SHOW: {
                ShowWindow(hwnd, SW_SHOW);
                ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
                if (g_hInputEdit) SetFocus(g_hInputEdit);
                return 0;
            }

            case WM_CHAT_CLIENT_HIDE: {
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }

            case WM_CHAT_CLIENT_NEW_MSG: {
                {
                    std::lock_guard<std::mutex> lock(g_cs);
                    for (const auto& line : g_pendingMessages) {
                        AppendMessageToHistory(line);
                    }
                    g_pendingMessages.clear();
                }

                ShowWindow(hwnd, SW_SHOW);
                ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
                FlashWindow(hwnd, TRUE);
                MessageBeep(MB_ICONASTERISK);
                return 0;
            }

            case WM_CHAT_CLIENT_CLOSE: {
                DestroyWindow(hwnd);
                return 0;
            }

            case WM_SETFOCUS:
                if (g_hInputEdit) SetFocus(g_hInputEdit);
                return 0;

            case WM_CLOSE:
                ShowWindow(hwnd, SW_HIDE);
                return 0;

            case WM_DESTROY:
                g_hClientChatWnd = NULL;
                g_hHistoryEdit = NULL;
                g_hInputEdit = NULL;
                g_hBtnSend = NULL;
                g_hHoveredBtn = NULL;
                g_inputHasFocus = false;
                if (g_hFontNormal) { DeleteObject(g_hFontNormal); g_hFontNormal = NULL; }
                if (g_hFontBold) { DeleteObject(g_hFontBold); g_hFontBold = NULL; }
                if (g_hBgBrush) { DeleteObject(g_hBgBrush); g_hBgBrush = NULL; }
                if (g_hWhiteBrush) { DeleteObject(g_hWhiteBrush); g_hWhiteBrush = NULL; }
                if (g_bmpChat) { delete g_bmpChat; g_bmpChat = nullptr; }
                if (g_bmpSend) { delete g_bmpSend; g_bmpSend = nullptr; }
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void ChatUIThreadProc() {
        g_uiThreadId = GetCurrentThreadId();

        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.lpfnWndProc = ClientChatWndProc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.lpszClassName = L"ClientChatClassW";
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        wc.hIcon = LoadAppIcon(wc.hInstance, false);
        wc.hIconSm = LoadAppIcon(wc.hInstance, true);
        RegisterClassExW(&wc);

        float scale = 1.0f;
        HDC hdc = GetDC(NULL);
        if (hdc) {
            scale = (float)GetDeviceCaps(hdc, LOGPIXELSY) / 96.0f;
            ReleaseDC(NULL, hdc);
        }

        int w = (int)std::round(400.0f * scale);
        int h = (int)std::round(490.0f * scale);

        RECT workArea = {};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
        int posX = workArea.right - w - (int)(16 * scale);
        int posY = workArea.bottom - h - (int)(16 * scale);
        if (posX < 20) posX = 20;
        if (posY < 20) posY = 20;

        g_hClientChatWnd = CreateWindowExW(WS_EX_TOPMOST, L"ClientChatClassW", L"Trò chuyện với Quản lý",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME,
            posX, posY, w, h, NULL, NULL, GetModuleHandle(NULL), NULL);

        g_isWindowReady = true;

        MSG msg;
        while (GetMessageW(&msg, NULL, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        g_isWindowReady = false;
        g_hClientChatWnd = NULL;
        g_uiThreadId = 0;
    }
}

namespace ClientChatWindow {

    void Initialize(TcpServer* controlServer) {
        g_controlServer = controlServer;

        if (!g_isThreadRunning.load()) {
            g_isThreadRunning = true;
            g_isWindowReady = false;
            g_uiThread = std::thread(ChatUIThreadProc);

            for (int i = 0; i < 50 && !g_isWindowReady.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
    }

    void Show() {
        if (g_hClientChatWnd && IsWindow(g_hClientChatWnd)) {
            PostMessageW(g_hClientChatWnd, WM_CHAT_CLIENT_SHOW, 0, 0);
        }
    }

    void Hide() {
        if (g_hClientChatWnd && IsWindow(g_hClientChatWnd)) {
            PostMessageW(g_hClientChatWnd, WM_CHAT_CLIENT_HIDE, 0, 0);
        }
    }

    void Toggle() {
        if (IsOpen()) {
            Hide();
        } else {
            Show();
        }
    }

    bool IsOpen() {
        return (g_hClientChatWnd && IsWindow(g_hClientChatWnd) && IsWindowVisible(g_hClientChatWnd));
    }

    void OnMessageReceived(const Protocol::ChatMessagePayload& msg) {
        std::wstring timeStr = GetCurrentTimeString();
        std::string senderStr = (strlen(msg.sender) > 0) ? msg.sender : "Quản lý";
        std::wstring senderW = Utils::Utf8ToWide(senderStr);
        std::wstring contentW = Utils::Utf8ToWide(msg.message);

        std::wstring formattedLine = timeStr + L" " + senderW + L": " + contentW;

        {
            std::lock_guard<std::mutex> lock(g_cs);
            g_pendingMessages.push_back(formattedLine);
        }

        if (g_hClientChatWnd && IsWindow(g_hClientChatWnd)) {
            PostMessageW(g_hClientChatWnd, WM_CHAT_CLIENT_NEW_MSG, 0, 0);
        }
    }

    void Close() {
        if (g_hClientChatWnd && IsWindow(g_hClientChatWnd)) {
            PostMessageW(g_hClientChatWnd, WM_CHAT_CLIENT_CLOSE, 0, 0);
        }
        if (g_isThreadRunning.load()) {
            g_isThreadRunning = false;
            if (g_uiThreadId != 0) {
                PostThreadMessageW(g_uiThreadId, WM_QUIT, 0, 0);
            }
            if (g_uiThread.joinable()) {
                g_uiThread.join();
            }
        }
        g_uiThreadId = 0;
        {
            std::lock_guard<std::mutex> lock(g_cs);
            g_pendingMessages.clear();
        }
        g_controlServer = nullptr;
    }
}
