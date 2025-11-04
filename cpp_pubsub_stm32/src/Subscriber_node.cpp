
#include <chrono>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <typeinfo>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>

/*
 * Subscriber_node.cpp
 * -------------------
 * This ROS2 node subscribes to the "Counting" topic (std_msgs::msg::String)
 * and forwards each received message to an STM32 microcontroller over a
 * POSIX serial port (UART) using termios. The serial device and baud rate
 * are configurable ROS parameters:
 *   - serial_device (string): e.g. /dev/ttyUSB0
 *   - baud_rate    (int)   : e.g. 115200
 *
 * Behavior summary:
 *  - Constructor: declares parameters and attempts to open/configure the
 *    serial port. Node keeps running even if opening the port fails.
 *  - topic_callback: logs the message and writes it to the serial port
 *    (adds a trailing newline so the STM32 can parse line-oriented input).
 *  - Destructor: closes the serial port cleanly.
 *
 * Notes for STM32 side:
 *  - The STM32 should open its UART at the same baud and parse incoming
 *    bytes; this code sends a newline-terminated ASCII string by default.
 */

using namespace std::placeholders;


#if __cplusplus < 201703L
#include <experimental/type_traits>
namespace std {
    template<typename From, typename To>
    constexpr bool is_convertible_v = is_convertible<From, To>::value;
}
#else
#include <type_traits>
#endif

#include "rclcpp/rclcpp.hpp"
#include "std_msgs/msg/string.hpp"

using namespace std::chrono_literals;


class SubscriberNode : public rclcpp::Node
{

  public:
    SubscriberNode(): Node("Subscriber_Node_to_STM32"), serial_fd_(-1)
    {
      // Parameters: serial device and baud rate.
      // These are declared as ROS parameters so you can override them at
      // runtime, for example with a launch file or `ros2 run` remapping.
      // Default device: /dev/ttyUSB0, default baud: 115200
      serial_device_ = this->declare_parameter<std::string>("serial_device", "/dev/ttyUSB0");
      baud_rate_ = this->declare_parameter<int>("baud_rate", 115200);

      // Try to open serial port; log errors but keep node running.
      if (!open_serial()) {
        RCLCPP_ERROR(this->get_logger(), "Failed to open serial port '%s' at %d bps", serial_device_.c_str(), baud_rate_);
      } else {
        RCLCPP_INFO(this->get_logger(), "Opened serial port '%s' at %d bps", serial_device_.c_str(), baud_rate_);
      }

      // Create the subscription to the "Counting" topic. The callback will
      // forward received text to the STM32 over UART.
      Subscriber_ = this->create_subscription<std_msgs::msg::String>(
        "Counting", 10, std::bind(&SubscriberNode::topic_callback, this, _1));
    }

    ~SubscriberNode()
    {
      // Ensure the serial port is closed cleanly when the node shuts down.
      close_serial();
    }

  private:
    // Opens the POSIX serial port and configures baud/8N1.
    // Steps performed:
    //  - open() the device file (e.g. /dev/ttyUSB0)
    //  - read current termios settings with tcgetattr
    //  - set input/output baud, 8 data bits, no parity, 1 stop bit (8N1)
    //  - disable software flow control (XON/XOFF) and hardware flow control
    //    (CRTSCTS)
    //  - set minimal read timeout values (VMIN/VTIME)
    //  - apply settings with tcsetattr
    // If anything fails we close the fd and return false so the node
    // can continue running (but will not send data until the port is opened).
    bool open_serial()
    {
      // Open serial device file. O_NOCTTY prevents this process from becoming
      // the controlling terminal for the device. O_SYNC ensures writes are
      // transmitted to the device (may block). Adjust flags if desired.
      serial_fd_ = open(serial_device_.c_str(), O_RDWR | O_NOCTTY | O_SYNC);
      if (serial_fd_ < 0) {
        // opening the device file failed (e.g. missing device or permissions)
        RCLCPP_ERROR(this->get_logger(), "open('%s') failed: %s", serial_device_.c_str(), std::strerror(errno));
        return false;
      }

      // Get current serial attributes so we can modify them.
      struct termios tty;
      if (tcgetattr(serial_fd_, &tty) != 0) {
        RCLCPP_ERROR(this->get_logger(), "tcgetattr failed: %s", std::strerror(errno));
        close(serial_fd_);
        serial_fd_ = -1;
        return false;
      }

      // Translate integer baud_rate_ to termios speed_t constant.
      speed_t speed;
      switch (baud_rate_) {
        case 9600: speed = B9600; break;
        case 19200: speed = B19200; break;
        case 38400: speed = B38400; break;
        case 57600: speed = B57600; break;
        case 115200: speed = B115200; break;
#ifdef B230400
        case 230400: speed = B230400; break;
#endif
        default:
          RCLCPP_WARN(this->get_logger(), "Unsupported baud %d; defaulting to 115200", baud_rate_);
          speed = B115200;
      }

      // Set input and output baud rates.
      cfsetospeed(&tty, speed);
      cfsetispeed(&tty, speed);

      // 8N1 configuration: 8 bits, no parity, 1 stop bit.
      tty.c_cflag = (tty.c_cflag & ~CSIZE) | CS8; // 8-bit chars
      tty.c_iflag &= ~IGNBRK; // disable break processing
      tty.c_lflag = 0; // no signaling chars, no echo, no canonical processing
      tty.c_oflag = 0; // no remapping, no delays

      // VMIN/VTIME: control blocking behaviour for reads (not used here heavily)
      tty.c_cc[VMIN]  = 1; // return after 1 byte is available
      tty.c_cc[VTIME] = 5; // 0.5 seconds read timeout

      // Disable software flow control (XON/XOFF)
      tty.c_iflag &= ~(IXON | IXOFF | IXANY);

      // Enable read and ignore modem control lines, clear parity/stop bits
      tty.c_cflag |= (CLOCAL | CREAD);
      tty.c_cflag &= ~(PARENB | PARODD);
      tty.c_cflag &= ~CSTOPB;
      tty.c_cflag &= ~CRTSCTS; // no hardware flow control

      // Apply the configuration immediately. If this fails, close the fd
      // and return false to indicate the serial port is unusable.
      if (tcsetattr(serial_fd_, TCSANOW, &tty) != 0) {
        RCLCPP_ERROR(this->get_logger(), "tcsetattr failed: %s", std::strerror(errno));
        close(serial_fd_);
        serial_fd_ = -1;
        return false;
      }

      // Drain and flush to be safe
      tcflush(serial_fd_, TCIOFLUSH);

      return true;
    }

    // Close the serial port if it is open.
    void close_serial()
    {
      if (serial_fd_ >= 0) {
        tcflush(serial_fd_, TCIOFLUSH);
        close(serial_fd_);
        serial_fd_ = -1;
        RCLCPP_INFO(this->get_logger(), "Serial port '%s' closed", serial_device_.c_str());
      }
    }

    // Write data (raw bytes) to serial; returns true on (likely) success.
    // Note: write() may write fewer bytes than requested; for simplicity we
    // assume the platform will write all bytes for small messages. For a
    // production system you might loop until all bytes are written.
    bool write_serial(const std::string & data)
    {
      if (serial_fd_ < 0) {
        return false;
      }
      ssize_t written = write(serial_fd_, data.c_str(), data.size());
      if (written < 0) {
        RCLCPP_ERROR(this->get_logger(), "Serial write failed: %s", std::strerror(errno));
        return false;
      }
      return (static_cast<size_t>(written) == data.size());
    }

    // Callback invoked for each received message on the "Counting" topic.
    // It logs the message and forwards it to the STM32 over UART. The
    // message is sent with a trailing '\n' so the STM32 can parse line
    // oriented input (you can change framing to suit your protocol).
    void topic_callback(const std_msgs::msg::String & msg)
    {
      RCLCPP_INFO(this->get_logger(), "I heard: '%s'", msg.data.c_str());

      // Prepare payload to send to STM32. You can change format here.
      // Here we append a newline so STM32 can parse lines.
      std::string payload = msg.data + "\n";

      if (serial_fd_ >= 0) {
        if (!write_serial(payload)) {
          RCLCPP_WARN(this->get_logger(), "Failed to send data over serial");
        }
      } else {
        // serial not open; log at debug level
        RCLCPP_DEBUG(this->get_logger(), "Serial port not open, not sending");
      }
    }

    rclcpp::Subscription<std_msgs::msg::String>::SharedPtr Subscriber_;
    int serial_fd_;
    std::string serial_device_;
    int baud_rate_;
};

int main(int argc, char * argv[])
{
  rclcpp::init(argc, argv);
  rclcpp::spin(std::make_shared<SubscriberNode>());
  rclcpp::shutdown();
  return 0;
}


