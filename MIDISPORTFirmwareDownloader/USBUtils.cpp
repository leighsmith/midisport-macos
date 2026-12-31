/*
 IMPORTANT: This Apple software is supplied to you by Apple Computer,
 Inc. ("Apple") in consideration of your agreement to the following terms,
 and your use, installation, modification or redistribution of this Apple
 software constitutes acceptance of these terms.  If you do not agree with
 these terms, please do not use, install, modify or redistribute this Apple
 software.
 
 In consideration of your agreement to abide by the following terms, and
 subject to these terms, Apple grants you a personal, non-exclusive
 license, under Apple’s copyrights in this original Apple software (the
 "Apple Software"), to use, reproduce, modify and redistribute the Apple
 Software, with or without modifications, in source and/or binary forms;
 provided that if you redistribute the Apple Software in its entirety and
 without modifications, you must retain this notice and the following text
 and disclaimers in all such redistributions of the Apple Software.
 Neither the name, trademarks, service marks or logos of Apple Computer,
 Inc. may be used to endorse or promote products derived from the Apple
 Software without specific prior written permission from Apple. Except as
 expressly stated in this notice, no other rights or licenses, express or
 implied, are granted by Apple herein, including but not limited to any
 patent rights that may be infringed by your derivative works or by other
 works in which the Apple Software may be incorporated.
 
 The Apple Software is provided by Apple on an "AS IS" basis.  APPLE MAKES
 NO WARRANTIES, EXPRESS OR IMPLIED, INCLUDING WITHOUT LIMITATION THE
 IMPLIED WARRANTIES OF NON-INFRINGEMENT, MERCHANTABILITY AND FITNESS FOR A
 PARTICULAR PURPOSE, REGARDING THE APPLE SOFTWARE OR ITS USE AND OPERATION
 ALONE OR IN COMBINATION WITH YOUR PRODUCTS.
 
 IN NO EVENT SHALL APPLE BE LIABLE FOR ANY SPECIAL, INDIRECT, INCIDENTAL OR
 CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 INTERRUPTION) ARISING IN ANY WAY OUT OF THE USE, REPRODUCTION,
 MODIFICATION AND/OR DISTRIBUTION OF THE APPLE SOFTWARE, HOWEVER CAUSED AND
 WHETHER UNDER THEORY OF CONTRACT, TORT (INCLUDING NEGLIGENCE), STRICT
 LIABILITY OR OTHERWISE, EVEN IF APPLE HAS BEEN ADVISED OF THE POSSIBILITY
 OF SUCH DAMAGE.  */

#include <AssertMacros.h>
#include <CoreServices/CoreServices.h>	// we need Debugging.h, CF, etc.
#include <IOKit/IOCFPlugIn.h>
#include <CoreFoundation/CFNumber.h>
#include <mach/mach_port.h>
#include <os/log.h>
#include <unistd.h>

// Always written to the system log, so a unit that is skipped can be diagnosed.
#define USBLog(format, ...) os_log(OS_LOG_DEFAULT, "MIDISPORT: " format, ##__VA_ARGS__)
#include "USBUtils.h"

#if DEBUG
	#include <stdio.h>
#endif

// _____________________________________________________________________________
USBDeviceManager::USBDeviceManager(CFRunLoopRef notifyRunLoop) :
	mRunLoop(notifyRunLoop)
{
	CFDictionaryRef matchingDict = NULL;

	mMasterDevicePort = NULL;
	mNotifyPort = NULL;
	mRunLoopSource = NULL;
	mDeviceAddIterator = NULL;
	mDeviceRemoveIterator = NULL;
	mIteratorsNeedEmptying = false;
	mRetryTimer = NULL;

    // Create a master port for communication with the I/O Kit.
	// This gets the master device mach port through which all messages
	// to the kernel go, and initiates communication with IOKit.
	__Require_noErr(IOMasterPort(MACH_PORT_NULL, &mMasterDevicePort), errexit);
	
	if (mRunLoop) {
#if DEBUG
        printf("mRunLoop true\n");
#endif
        // To set up asynchronous notifications, create a notification port and
        // add its run loop event source to the program’s run loop
		mNotifyPort = IONotificationPortCreate(mMasterDevicePort);
		__Require(mNotifyPort != NULL, errexit);
		mRunLoopSource = IONotificationPortGetRunLoopSource(mNotifyPort);
		__Require(mRunLoopSource != NULL, errexit);
		//printf("mRunLoopSource retain count %d initially\n", (int)CFGetRetainCount(mRunLoopSource));
		
		CFRunLoopAddSource(mRunLoop, mRunLoopSource, kCFRunLoopDefaultMode);
		//printf("mRunLoopSource retain count %d after adding to run loop\n", (int)CFGetRetainCount(mRunLoopSource));
		
        // Set up matching dictionary for class IOUSBDevice and its subclasses
		matchingDict = IOServiceMatching(kIOUSBDeviceClassName); 
		__Require(matchingDict != NULL, errexit);
        
        // Retain additional dictionary references because each call to
        // IOServiceAddMatchingNotification consumes one reference
        matchingDict = (CFMutableDictionaryRef) CFRetain(matchingDict);
        matchingDict = (CFMutableDictionaryRef) CFRetain(matchingDict);

        // Now set up two notifications: one to be called when a raw device
        // is first matched by the I/O Kit and another to be called when the
        // device is terminated.
        // Notification of first match:
        // TODO Changed from kIOPublishNotification to kIOFirstMatchNotification
		__Require_noErr(IOServiceAddMatchingNotification(mNotifyPort, kIOFirstMatchNotification, matchingDict, DeviceAddCallback, this, &mDeviceAddIterator), errexit);

        // Notification of termination:
		__Require_noErr(IOServiceAddMatchingNotification(mNotifyPort, kIOTerminatedNotification, matchingDict, DeviceRemoveCallback, this, &mDeviceRemoveIterator), errexit);
		
		// empty the iterators
		mIteratorsNeedEmptying = true;
	}
	
errexit:
	if (matchingDict != NULL)
		CFRelease(matchingDict);
}

USBDeviceManager::~USBDeviceManager()
{
	for (BusyDeviceList::iterator it = mBusyDevices.begin(); it != mBusyDevices.end(); ++it)
		IOObjectRelease(it->device);
	mBusyDevices.clear();
	StopRetryTimer();

	if (mRunLoop != NULL && mRunLoopSource != NULL) {
		if (CFRunLoopContainsSource(mRunLoop, mRunLoopSource, kCFRunLoopDefaultMode)) {
			CFRunLoopRemoveSource(mRunLoop, mRunLoopSource, kCFRunLoopDefaultMode);
			//printf("mRunLoopSource retain count %d after removing from run loop\n", (int)CFGetRetainCount(mRunLoopSource));
		}
	}
	if (mRunLoopSource != NULL)
		CFRelease(mRunLoopSource);
	
	if (mDeviceAddIterator != (io_iterator_t) NULL)
		IOObjectRelease(mDeviceAddIterator);
	
	if (mDeviceRemoveIterator != (io_iterator_t) NULL)
		IOObjectRelease(mDeviceRemoveIterator);

	//if (mNotifyPort)
	//	IOObjectRelease(mNotifyPort);	// IONotificationPortDestroy crashes if called twice!

	if (mMasterDevicePort)
		mach_port_deallocate(mach_task_self(), mMasterDevicePort);
}

void USBDeviceManager::DeviceAddCallback(void *refcon, io_iterator_t it)
{
	((USBDeviceManager *)refcon)->DevicesAdded(it);
}

void USBDeviceManager::DeviceRemoveCallback(void *refcon, io_iterator_t it)
{
	((USBDeviceManager *)refcon)->DevicesRemoved(it);
}


// _____________________________________________________________________________
void	USBDeviceManager::ScanDevices()
{
	if (mMasterDevicePort == 0) return;

	if (mIteratorsNeedEmptying) {
#if DEBUG
        printf("mIteratorsNeedEmptying in USBDeviceManager::ScanDevices()\n");
#endif
        mIteratorsNeedEmptying = false;
        DevicesAdded(mDeviceAddIterator);
        DevicesRemoved(mDeviceRemoveIterator);
        return;
	}

	io_iterator_t	devIter      = NULL;
	CFDictionaryRef	matchingDict = NULL;

	// Create a matching dictionary that specifies an IOService class match.
	matchingDict = IOServiceMatching(kIOUSBDeviceClassName); 
	__Require(matchingDict != NULL, errexit);
 
	// Find an IOService object currently registered by IOKit that match a 
	// dictionary, and get an iterator for it
	__Require_noErr(IOServiceGetMatchingServices(mMasterDevicePort, matchingDict, &devIter), errexit);
	matchingDict = NULL;	// Finish handoff of matchingDict
	
	DevicesAdded(devIter);

errexit:
	if (devIter != (io_iterator_t) NULL)
		IOObjectRelease(devIter);
		
	if (matchingDict)
		CFRelease(matchingDict); 
}

void	USBDeviceManager::DevicesRemoved(io_iterator_t devIter)
{
	io_service_t	ioDeviceObj			= NULL;

	while ((ioDeviceObj = IOIteratorNext(devIter)) != (io_iterator_t) NULL) {
#if DEBUG
		printf("removed device 0x%X\n", (int)ioDeviceObj);
#endif
		for (BusyDeviceList::iterator it = mBusyDevices.begin(); it != mBusyDevices.end(); ++it) {
			if (IOObjectIsEqualTo(it->device, ioDeviceObj)) {
				IOObjectRelease(it->device);
				mBusyDevices.erase(it);
				break;
			}
		}
		DeviceRemoved(ioDeviceObj);
		IOObjectRelease(ioDeviceObj);
	}
}

// Name of the process that has the device open, if macOS publishes it.
static void	LogDeviceOwner(io_service_t ioDeviceObj)
{
	char owner[128] = "not published";
	CFTypeRef property = IORegistryEntryCreateCFProperty(ioDeviceObj, CFSTR("UsbExclusiveOwner"), kCFAllocatorDefault, 0);

	if (property != NULL) {
		if (CFGetTypeID(property) == CFStringGetTypeID())
			CFStringGetCString((CFStringRef) property, owner, sizeof(owner), kCFStringEncodingUTF8);
		CFRelease(property);
	}
	USBLog("the unit is already open. Owner: %{public}s", owner);
}

void	USBDeviceManager::DevicesAdded(io_iterator_t devIter)
{
	io_service_t	ioDeviceObj;

	while ((ioDeviceObj = IOIteratorNext(devIter)) != (io_service_t) 0) {
		if (DeviceAdded(ioDeviceObj, true) && mRunLoop != NULL) {
			// Something else has the unit open. macOS sends no second notification when it becomes
			// free, so keep a reference and try again from a timer.
			BusyDevice busy = { ioDeviceObj, 0 };	// keeps the reference from the iterator
			LogDeviceOwner(ioDeviceObj);
			mBusyDevices.push_back(busy);
			StartRetryTimer();
		}
		else
			IOObjectRelease(ioDeviceObj);
	}
}

// Try the busy units again. The timer does not block, so the other units keep running.
// Every 0.25 s for the first 10 s, then every 2 s until the unit opens or is disconnected.
void	USBDeviceManager::RetryBusyDevices()
{
	BusyDeviceList devices;

	devices.swap(mBusyDevices);
	for (BusyDeviceList::iterator it = devices.begin(); it != devices.end(); ++it) {
		int attempt = ++it->attempts;
		bool tryNow = attempt <= 40 || attempt % 8 == 0;

		if (!tryNow || DeviceAdded(it->device, false)) {
			if (attempt == 40)
				LogDeviceOwner(it->device);
			mBusyDevices.push_back(*it);
		}
		else {
			USBLog("the busy unit was handled after %{public}d timer ticks", attempt);
			IOObjectRelease(it->device);
		}
	}
	if (mBusyDevices.empty())
		StopRetryTimer();
}

void	USBDeviceManager::RetryTimerCallback(CFRunLoopTimerRef timer, void *info)
{
	((USBDeviceManager *)info)->RetryBusyDevices();
}

void	USBDeviceManager::StartRetryTimer()
{
	if (mRetryTimer != NULL)
		return;
	CFRunLoopTimerContext context = { 0, this, NULL, NULL, NULL };
	mRetryTimer = CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 0.25, 0.25, 0, 0, RetryTimerCallback, &context);
	if (mRetryTimer != NULL)
		CFRunLoopAddTimer(mRunLoop, mRetryTimer, kCFRunLoopDefaultMode);
}

void	USBDeviceManager::StopRetryTimer()
{
	if (mRetryTimer != NULL) {
		CFRunLoopTimerInvalidate(mRetryTimer);
		CFRelease(mRetryTimer);
		mRetryTimer = NULL;
	}
}

// Open and start one unit, if it is ours. Does not consume the reference to ioDeviceObj.
// Returns true if the unit is ours but something else has it open.
bool	USBDeviceManager::DeviceAdded(io_service_t ioDeviceObj, bool logOpen)
{
	bool			busy = false;

	{
		IOCFPlugInInterface 	**ioPlugin;
		IOUSBDeviceInterface 	**deviceIntf = NULL;
		IOReturn	 			kr;
		SInt32 					score;
		UInt16					devVendor;
		UInt16					devProduct;
        UInt16                  devReleaseNumber;
		bool					keepOpen = false;

        // Get self pointer to device.
        kr = IOCreatePlugInInterfaceForService(ioDeviceObj,
                                               kIOUSBDeviceUserClientTypeID,
                                               kIOCFPlugInInterfaceID,
                                               &ioPlugin, &score);
        // There is at least one I/O service that matches the USBDeviceUserClient and plugin interface, that seems to return kIOReturnNoResources.
        // This seems to be benign (but difficult to identify properly). We let it slide.
        if ((kr != kIOReturnSuccess) || !ioPlugin) {
#if DEBUG
            printf("Unable to create a plug-in (%08x)\n", kr);
#endif
            return false;
        }

        // Now create the device interface
		kr = (*ioPlugin)->QueryInterface(ioPlugin,
                                         CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID),
                                         (LPVOID *)&deviceIntf);
        // Don't need the intermediate plug-in after device interface is created
		(*ioPlugin)->Release(ioPlugin);
		ioPlugin = NULL;
		__Require_String(kr == kIOReturnSuccess, nextDevice, "QueryInterface failed");

		// Get device info
		__Require_noErr((*deviceIntf)->GetDeviceVendor(deviceIntf, &devVendor), nextDevice);
		__Require_noErr((*deviceIntf)->GetDeviceProduct(deviceIntf, &devProduct), nextDevice);
        __Require_noErr((*deviceIntf)->GetDeviceReleaseNumber(deviceIntf, &devReleaseNumber), nextDevice);
		
		if (MatchDevice(deviceIntf, devVendor, devProduct)) {
			bool						deviceOpen = false;
			UInt8						numConfigs;
			IOUSBConfigurationDescriptorPtr configDesc;	
			IOUSBInterfaceInterface		**interfaceIntf = NULL;
			io_iterator_t				intfIter = 0;
			UInt8 						intfNumber = 0;
			io_service_t 				ioInterfaceObj = NULL;
			IOUSBFindInterfaceRequest 	intfRequest;
			UInt8						desiredInterface = 0, desiredAltSetting = 0;
#if DEBUG
            int interfaceIndex		= 0;
#endif

			// Found a device match
#if DEBUG
			printf("scanning devices, matched device 0x%X: vendor 0x%x, product 0x%x, release %d\n", (int)ioDeviceObj, (int)devVendor, (int)devProduct, (int)devReleaseNumber);
#endif

			// Make sure it has at least one configuration
			__Require_noErr((*deviceIntf)->GetNumberOfConfigurations(deviceIntf, &numConfigs), nextDevice);
			__Require(numConfigs > 0, nextDevice);

			// Get a pointer to the configuration descriptor for index 0
			__Require_noErr((*deviceIntf)->GetConfigurationDescriptorPtr(deviceIntf, 0, &configDesc), nextDevice);
#if DEBUG
            printf("Setting configuration %d\n", (int)configDesc->bConfigurationValue);
#endif

			// Open the device
			kr = (*deviceIntf)->USBDeviceOpen(deviceIntf);
			if (logOpen || kr != kIOReturnExclusiveAccess)
				USBLog("found product 0x%{public}x version 0x%{public}x, open result 0x%{public}x", devProduct, devReleaseNumber, kr);
			if (kr != kIOReturnSuccess) {
				busy = (kr == kIOReturnExclusiveAccess);
				goto nextDevice;
			}
			deviceOpen = true;

			// Set the configuration
			//require_noerr((*deviceIntf)->GetConfiguration(deviceIntf, &curConfig), closeDevice);
			kr = (*deviceIntf)->SetConfiguration(deviceIntf, configDesc->bConfigurationValue);
			if (kr != kIOReturnSuccess) {
				USBLog("product 0x%{public}x: SetConfiguration failed 0x%{public}x", devProduct, kr);
				goto closeDevice;
			}
#if DEBUG
            printf("Correctly set the configuration %d\n", (int)configDesc->bConfigurationValue);
#endif
            // Get the interface number for this device
			GetInterfaceToUse(deviceIntf, desiredInterface, desiredAltSetting);
            // Delay 5mS, as it seems sometimes the interface iterator can find no interfaces, possibly from a race condition.
            mach_timespec_t delay;
            delay.tv_sec = 0;	// was not initialised, so the wait could have any length
            delay.tv_nsec = 5000000;
            IOKitWaitQuiet(mMasterDevicePort, &delay);

			// Create the interface iterator
			intfRequest.bInterfaceClass		= kIOUSBFindInterfaceDontCare;
			intfRequest.bInterfaceSubClass	= kIOUSBFindInterfaceDontCare;
			intfRequest.bInterfaceProtocol	= kIOUSBFindInterfaceDontCare;
			intfRequest.bAlternateSetting	= desiredAltSetting;
			
			// SetConfiguration makes macOS build the interfaces again, in the background. An iterator that is
			// created too early is empty, and the unit was then skipped. Try again for up to 2 seconds.
			for (int attempt = 0; attempt < 100; attempt++) {
				kr = (*deviceIntf)->CreateInterfaceIterator(deviceIntf, &intfRequest, &intfIter);
				if (kr == kIOReturnSuccess && (ioInterfaceObj = IOIteratorNext(intfIter)) != (io_service_t) 0) {
					USBLog("product 0x%{public}x: interface found after %{public}d retries", devProduct, attempt);
					break;
				}
				if (intfIter != (io_iterator_t) 0) {
					IOObjectRelease(intfIter);
					intfIter = 0;
				}
				usleep(20000);
			}
			if (ioInterfaceObj == (io_service_t) 0) {
				USBLog("product 0x%{public}x: no USB interface found, 0x%{public}x", devProduct, kr);
				goto closeDevice;
			}
#if DEBUG
            printf("Correctly created the interface iterator\n");
#endif

			for ( ; ioInterfaceObj != (io_service_t) 0; ioInterfaceObj = IOIteratorNext(intfIter)) {
#if DEBUG
				printf("interface index %d\n", interfaceIndex++);
#endif
				__Require_noErr(IOCreatePlugInInterfaceForService(ioInterfaceObj, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &ioPlugin, &score), nextInterface);

				kr = (*ioPlugin)->QueryInterface(ioPlugin, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID), (LPVOID *)&interfaceIntf);
				(*ioPlugin)->Release(ioPlugin);
				ioPlugin = NULL;
				__Require_String(kr == kIOReturnSuccess && interfaceIntf != NULL, nextInterface, "QueryInterface for USB interface failed");

				__Require_noErr((*interfaceIntf)->GetInterfaceNumber(interfaceIntf, &intfNumber), nextInterface);
				if (desiredInterface == intfNumber) {	// here's the one we want
#if DEBUG
					printf("found desired interface %d\n", intfNumber);
#endif
					kr = (*interfaceIntf)->USBInterfaceOpen(interfaceIntf);
					if (kr != kIOReturnSuccess) {
						USBLog("product 0x%{public}x: USBInterfaceOpen failed 0x%{public}x", devProduct, kr);
						goto nextInterface;
					}
					keepOpen = FoundInterface(ioDeviceObj, ioInterfaceObj, deviceIntf, interfaceIntf, devVendor, devProduct, desiredInterface, desiredAltSetting);
					USBLog("product 0x%{public}x: in use = %{public}d", devProduct, keepOpen);
#if DEBUG
                    printf("keeping it open = %d\n", keepOpen);
#endif
					if (!keepOpen)
						__Verify_noErr((*interfaceIntf)->USBInterfaceClose(interfaceIntf));
					break; // would never match more than one interface per device
				}
nextInterface:	IOObjectRelease(ioInterfaceObj);
				if (interfaceIntf != NULL && !keepOpen)
					(*interfaceIntf)->Release(interfaceIntf);
			} // end interface loop
#if DEBUG
            // Some iterators will be made invalid if changes are made to the structure they are iterating over. This checks the
            // iterator is still valid and should be called when IOIteratorNext returns zero. An invalid iterator can be reset and the
            // iteration restarted. However, in race conditions, the iterator will return NULL, but be described as valid. So the solution is
            // to add some small delay.
            printf("iterator is valid %d\n", IOIteratorIsValid(intfIter));
            // IOIteratorReset(intfIter);
#endif

closeDevice:
#if DEBUG
            printf("closing device, was open = %d, keep open = %d, deviceIntf = 0x%p\n", deviceOpen, keepOpen, deviceIntf);
#endif
			if (intfIter != (io_iterator_t) NULL)
				IOObjectRelease(intfIter);
			if (deviceOpen && !keepOpen)
				__Verify_noErr((*deviceIntf)->USBDeviceClose(deviceIntf));
		} // end if vendor/product match
nextDevice:
		if (deviceIntf != NULL && !keepOpen)
			(*deviceIntf)->Release(deviceIntf);
	}
	return busy;
}
