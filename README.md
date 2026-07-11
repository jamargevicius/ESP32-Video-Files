# ESP32-Video-Files

BACKGROUND:
A video file is created by taking "snapshots" with a camera, at a framerate. For example, a 15 fps (frame per second) rate would have the camera taking a photo every 66 mSec. However to make it into a video file that can be read by a media program (e.g. an .avi, .mp4 or H.264 file), it is necessary to "bundle up" the "snapshots" into a big file with a special header, do some compression and possible encryption. 

However, the ESP32 has a major limitation: From google: "An ESP32 cannot easily encode standard video files (like MP4 or H.264) in real-time due to the lack of hardware encoders, limited RAM (typically 520KB), and relatively slow CPU speeds. Instead, it relies on MJPEG encoding, which is essentially a sequence of individual JPEG images stitched together" 

"When you use MJPEG (Motion JPEG), the video is stored as a sequence of independent, consecutive JPEG images. This encoding style results in larger file sizes but is highly compatible and easy for editing software to process because it doesn’t rely on complex inter-frame prediction"

The ESP32 can't generate a .mp4 or H.264 file, but it can generate .avi files real-time. from google: "AVI (Audio Video Interleave) is just a container format (like a box). Inside that box, you can encode the video using a variety of different codecs, such as MJPEG, DivX, XviD, or even uncompressed formats."

This project creates .avi files.

THIS PROJECT:
Objective: Create video files and email them using XIAO ESP32S3-sense with it's OVxxxx camera. Though specific to this device, any ESP32 with a camera should work (the pinouts may be different, so that would be where the "should" part comes in ;--)  Rui and Sara Santos' Random Nerd Tutorial book entitle "ESP32-CAM Projects" is an excellent intro to simple camera projects (though it deals with "snapshot" and doesn't discuss video file creation, which is why I've created this project :--)

This project is developed in Visual Code Studio (VCS), but could run in Arduino IDE with proper library support (I don't
   go into this - I just use VCS for its speed in recompiling after a small change)
   
There are 3 OV cameras that can be used with the XIAO and other devices:
OV2640 - 2Mpix (1600x1200 max)
OV3660 - 3Mpix (2048x1536 max) - best for low light levels
OV5460 - 5Mpix (2592x1944 max) - has autofocus and is highest resolution

I provide files for 2 projects that use the OV5460 camera (though any other could be used):
1) email4secVideoOnReset - on power-up/reset, captures just one 4 second video using the OV5460 camera,
    formats it as a .avi file, and emails it 
3) email4secVideoOnButtonPush - when the active-lo button is pushed (on GPIO43), the OV5460 camera takes a 4 sec video,
    formats it as a .avi file and emails it.  The active-hi LED on GPIO6 turns on when recording.
   Note that instead of the button, you can use a motion sensor or some other trigger. Also you can change the
   4 second duration in the code by searching on "4 seconds"

2 files provided for each VCS project are: the main.cpp (in the src folder), and the platformio file

You must put in the necessary WiFi SSID and passwords for your environment, and provide the email credentials.
Here is the code snippet that needs to be changed:

#define WIFI_SSID        "xxxxx"
#define WIFI_PASSWORD    "xxxxx"

#define SMTP_HOST        "smtp.gmail.com"
#define SMTP_PORT        465                       // implicit-TLS submission port
#define AUTHOR_EMAIL     "xxxxx@gmail.com"  // the account that SENDS
#define AUTHOR_PASSWORD  "xxxxx"        // Gmail APP password (spaces removed — Google only displays them in groups)
#define RECIPIENT_EMAIL  "xxxxx@gmail.com"

Google "how to send emails from ESP32 to a gmail account", and follow the directions. 

To view the files, the best application is the VLC Media Player. It presents the .avi file right away.  Other media players may complain that they don't support the format. 

Good luck! 




