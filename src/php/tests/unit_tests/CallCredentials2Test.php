<?php
/*
 *
 * Copyright 2015 gRPC authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 */

class CallCredentials2Test extends \PHPUnit\Framework\TestCase
{
    private $server;
    private $port;
    private $host_override;
    private $channel;

    public function setUp(): void
    {
        $credentials = Grpc\ChannelCredentials::createSsl(
            file_get_contents(dirname(__FILE__).'/../data/ca.pem'));
        $server_credentials = Grpc\ServerCredentials::createSsl(
            null,
            file_get_contents(dirname(__FILE__).'/../data/server1.key'),
            file_get_contents(dirname(__FILE__).'/../data/server1.pem'));
        $this->server = new Grpc\Server();
        $this->port = $this->server->addSecureHttp2Port('0.0.0.0:0',
                                              $server_credentials);
        $this->server->start();
        $this->host_override = 'foo.test.google.fr';
        $this->channel = new Grpc\Channel(
            'localhost:'.$this->port,
            [
            'force_new' => true,
            'grpc.ssl_target_name_override' => $this->host_override,
            'grpc.default_authority' => $this->host_override,
            'credentials' => $credentials,
            ]
        );
    }

    public function tearDown(): void
    {
        unset($this->channel);
        unset($this->server);
    }

    public function callbackFunc($context)
    {
        $this->assertTrue(is_string($context->service_url));
        $this->assertTrue(is_string($context->method_name));

        return ['k1' => ['v1'], 'k2' => ['v2']];
    }

    public function testCreateFromPlugin()
    {
        $deadline = Grpc\Timeval::infFuture();
        $status_text = 'xyz';
        $call = new Grpc\Call($this->channel,
                              '/abc/phony_method',
                              $deadline,
                              $this->host_override);

        $call_credentials = Grpc\CallCredentials::createFromPlugin(
            array($this, 'callbackFunc'));
        $call->setCredentials($call_credentials);

        $event = $call->startBatch([
            Grpc\OP_SEND_INITIAL_METADATA => [],
            Grpc\OP_SEND_CLOSE_FROM_CLIENT => true,
        ]);

        $this->assertTrue($event->send_metadata);
        $this->assertTrue($event->send_close);

        $event = $this->server->requestCall();

        $this->assertTrue(is_array($event->metadata));
        $metadata = $event->metadata;
        $this->assertTrue(array_key_exists('k1', $metadata));
        $this->assertTrue(array_key_exists('k2', $metadata));
        $this->assertSame($metadata['k1'], ['v1']);
        $this->assertSame($metadata['k2'], ['v2']);

        $this->assertSame('/abc/phony_method', $event->method);
        $server_call = $event->call;

        $event = $server_call->startBatch([
            Grpc\OP_SEND_INITIAL_METADATA => [],
            Grpc\OP_SEND_STATUS_FROM_SERVER => [
                'metadata' => [],
                'code' => Grpc\STATUS_INVALID_ARGUMENT,
                'details' => $status_text,
            ],
            Grpc\OP_RECV_CLOSE_ON_SERVER => true,
        ]);

        $this->assertTrue($event->send_metadata);
        $this->assertTrue($event->send_status);
        $this->assertFalse($event->cancelled);

        $event = $call->startBatch([
            Grpc\OP_RECV_INITIAL_METADATA => true,
            Grpc\OP_RECV_STATUS_ON_CLIENT => true,
        ]);

        $this->assertSame([], $event->metadata);
        $status = $event->status;
        $this->assertSame([], $status->metadata);
        $this->assertSame(Grpc\STATUS_INVALID_ARGUMENT, $status->code);
        $this->assertSame($status_text, $status->details);

        unset($call);
        unset($server_call);
    }

    public function invalidKeyCallbackFunc($context)
    {
        $this->assertTrue(is_string($context->service_url));
        $this->assertTrue(is_string($context->method_name));

        return ['K1' => ['v1']];
    }

    public function testCompositePluginCallbacks()
    {
        $called = [];
        $first = Grpc\CallCredentials::createFromPlugin(function ($context) use (&$called) {
            $called[] = 'first';
            return ['first' => ['one']];
        });
        $second = Grpc\CallCredentials::createFromPlugin(function ($context) use (&$called) {
            $called[] = 'second';
            return ['second' => ['two']];
        });
        $call = new Grpc\Call($this->channel, '/abc/phony_method',
                              Grpc\Timeval::infFuture(), $this->host_override);
        $call->setCredentials(Grpc\CallCredentials::createComposite($first, $second));
        $call->startBatch([Grpc\OP_SEND_INITIAL_METADATA => [],
                           Grpc\OP_SEND_CLOSE_FROM_CLIENT => true]);
        $event = $this->server->requestCall();
        $this->assertSame(['first', 'second'], $called);
        $this->assertSame(['one'], $event->metadata['first']);
        $this->assertSame(['two'], $event->metadata['second']);
    }

    public function testPluginRetainsClosureCapture()
    {
        $capture = (object) ['value' => 'retained'];
        $credentials = Grpc\CallCredentials::createFromPlugin(function ($context) use ($capture) {
            return ['capture' => [$capture->value]];
        });
        unset($capture);
        gc_collect_cycles();
        $call = new Grpc\Call($this->channel, '/abc/phony_method',
                              Grpc\Timeval::infFuture(), $this->host_override);
        $call->setCredentials($credentials);
        $call->startBatch([Grpc\OP_SEND_INITIAL_METADATA => [],
                           Grpc\OP_SEND_CLOSE_FROM_CLIENT => true]);
        $event = $this->server->requestCall();
        $this->assertSame(['retained'], $event->metadata['capture']);
    }

    public function testPluginOutlivesPhpCredentialsDuringCall()
    {
        $credentials = Grpc\CallCredentials::createFromPlugin(function ($context) use (&$credentials) {
            $credentials = null;
            return ['released' => ['ok']];
        });
        $call = new Grpc\Call($this->channel, '/abc/phony_method',
                              Grpc\Timeval::infFuture(), $this->host_override);
        $call->setCredentials($credentials);
        $call->startBatch([Grpc\OP_SEND_INITIAL_METADATA => [],
                           Grpc\OP_SEND_CLOSE_FROM_CLIENT => true]);
        $event = $this->server->requestCall();
        $this->assertSame(['ok'], $event->metadata['released']);
        unset($call, $event);
    }

    public function testPluginReleasesClosureCapture()
    {
        $destroyed = false;
        $capture = new class($destroyed) {
            private $destroyed;

            public function __construct(&$destroyed)
            {
                $this->destroyed = &$destroyed;
            }

            public function __destruct()
            {
                $this->destroyed = true;
            }
        };
        $credentials = Grpc\CallCredentials::createFromPlugin(function ($context) use ($capture) {
            return ['capture' => ['retained']];
        });
        unset($capture);
        $call = new Grpc\Call($this->channel, '/abc/phony_method',
                              Grpc\Timeval::infFuture(), $this->host_override);
        $call->setCredentials($credentials);
        $call->startBatch([Grpc\OP_SEND_INITIAL_METADATA => [],
                           Grpc\OP_SEND_CLOSE_FROM_CLIENT => true]);
        $event = $this->server->requestCall();
        $this->assertSame(['retained'], $event->metadata['capture']);
        $this->assertFalse($destroyed);
        $server_call = $event->call;
        $server_call->startBatch([
            Grpc\OP_SEND_INITIAL_METADATA => [],
            Grpc\OP_SEND_STATUS_FROM_SERVER => [
                'metadata' => [], 'code' => Grpc\STATUS_OK, 'details' => '',
            ],
            Grpc\OP_RECV_CLOSE_ON_SERVER => true,
        ]);
        $event = $call->startBatch([Grpc\OP_RECV_STATUS_ON_CLIENT => true]);
        $this->assertSame(Grpc\STATUS_OK, $event->status->code);
        unset($credentials, $call, $event, $server_call);
        $deadline = Grpc\Timeval::now()->add(new Grpc\Timeval(100000));
        $this->channel->watchConnectivityState(
            $this->channel->getConnectivityState(false), $deadline);
        gc_collect_cycles();
        $this->assertTrue($destroyed);
    }

    public function testThrowingPluginExceptionReachesCaller()
    {
        $credentials = Grpc\CallCredentials::createFromPlugin(function ($context) {
            throw new RuntimeException('plugin exception');
        });
        $call = new Grpc\Call($this->channel, '/abc/phony_method',
                              Grpc\Timeval::infFuture(), $this->host_override);
        $call->setCredentials($credentials);
        $this->expectException(RuntimeException::class);
        $this->expectExceptionMessage('plugin exception');
        $call->startBatch([Grpc\OP_SEND_INITIAL_METADATA => [],
                           Grpc\OP_SEND_CLOSE_FROM_CLIENT => true,
                           Grpc\OP_RECV_STATUS_ON_CLIENT => true]);
    }

    public function testCallbackWithInvalidKey()
    {
        $deadline = Grpc\Timeval::infFuture();
        $status_text = 'xyz';
        $call = new Grpc\Call($this->channel,
                              '/abc/phony_method',
                              $deadline,
                              $this->host_override);

        $call_credentials = Grpc\CallCredentials::createFromPlugin(
            array($this, 'invalidKeyCallbackFunc'));
        $call->setCredentials($call_credentials);

        $event = $call->startBatch([
            Grpc\OP_SEND_INITIAL_METADATA => [],
            Grpc\OP_SEND_CLOSE_FROM_CLIENT => true,
            Grpc\OP_RECV_STATUS_ON_CLIENT => true,
        ]);

        $this->assertTrue($event->send_metadata);
        $this->assertTrue($event->send_close);
        $this->assertTrue($event->status->code == Grpc\STATUS_UNAVAILABLE);
    }

    public function invalidReturnCallbackFunc($context)
    {
        $this->assertTrue(is_string($context->service_url));
        $this->assertTrue(is_string($context->method_name));

        return 'a string';
    }

    public function testCallbackWithInvalidReturnValue()
    {
        $deadline = Grpc\Timeval::infFuture();
        $status_text = 'xyz';
        $call = new Grpc\Call($this->channel,
                              '/abc/phony_method',
                              $deadline,
                              $this->host_override);

        $call_credentials = Grpc\CallCredentials::createFromPlugin(
            array($this, 'invalidReturnCallbackFunc'));
        $call->setCredentials($call_credentials);

        $event = $call->startBatch([
            Grpc\OP_SEND_INITIAL_METADATA => [],
            Grpc\OP_SEND_CLOSE_FROM_CLIENT => true,
            Grpc\OP_RECV_STATUS_ON_CLIENT => true,
        ]);

        $this->assertTrue($event->send_metadata);
        $this->assertTrue($event->send_close);
        $this->assertTrue($event->status->code == Grpc\STATUS_UNAVAILABLE);
    }
}
