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
