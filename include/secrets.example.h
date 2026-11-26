// Copy this file to include/secrets.h and fill in real values.
// include/secrets.h is gitignored — never commit it.
#pragma once

#define WIFI_SSID       "your-wifi-name"
#define WIFI_PASSWORD   "your-wifi-password"

// Bot User OAuth Token (xoxb-...) from https://api.slack.com/apps -> your app -> OAuth & Permissions.
// The app needs the chat:write scope, and the bot must be invited to the channel (/invite @YourApp).
#define SLACK_BOT_TOKEN "xoxb-REPLACE-ME"

// Channel name or ID. The channel ID (e.g. C0123456789, from channel details) is the most reliable.
#define SLACK_CHANNEL   "sirin-labs-project"

// Solarman / Deye Wi-Fi logger (dongle) on the local network.
#define DONGLE_IP       "192.168.1.100"   // give it a fixed IP in your router's DHCP settings
#define DONGLE_SERIAL   3119097038UL      // logger serial (not the inverter serial)
// #define DONGLE_PORT       8899
// #define DEYE_MODBUS_SLAVE 1
// #define DEYE_THREE_PHASE              // uncomment for three-phase hybrids (SG04LP3 etc.)
